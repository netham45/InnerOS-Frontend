/* radv-balloon-prt-map.c: ps5_balloon_visit_range (gpu-server/core/ps5_balloon_heap.h), the walk radv_ps5_prt.c's ps5_prt_map() uses to bind a balloon-backed buffer into the PRT aperture.
 * Model of the console's bind: every visit stands for one sceKernelMapDirectMemory(va + offset, bytes, ..., sdk_offset); the check rebuilds the bound range from the visits and compares it,
 * byte for byte, with what the groups hold.  pf183: the bind of a balloon buffer failed, the PRT aperture was latched broken and the compositor's Vulkan device was lost.
 * gcc -O2 -Wall -Wextra -I gpu-server/core -o t deps/mesa/tests/radv-balloon-prt-map.c && ./t */
#include <errno.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include "ps5_balloon_heap.h"

#define G PS5_BALLOON_GROUP_BYTES
static int failures, checks;
#define CHECK(c) do { checks++; if (!(c)) { failures++; printf("FAIL line %d: %s\n", __LINE__, #c); } } while (0)

struct model { uint64_t base; uint64_t want_len; uint64_t covered; int visits; int refuse_at; uint64_t next_off; bool contiguous; };
/* ground truth: the SDK offset of byte x of the buffer, from the groups */
static const struct ps5_balloon_group *g_groups;
static uint32_t g_count;
static uint64_t truth(uint64_t x)
{
	uint64_t pos = 0;
	for (uint32_t i = 0; i < g_count; i++) {
		uint64_t e = ps5_balloon_extent_bytes(&g_groups[i]);
		if (x < pos + e) return g_groups[i].sdk_offset + (x - pos);
		pos += e;
	}
	return UINT64_MAX;
}
static bool visit(void *d, uint64_t off, uint64_t bytes, uint64_t sdk)
{
	struct model *m = d;
	m->visits++;
	if (m->refuse_at && m->visits == m->refuse_at) return false;
	if (off != m->next_off) m->contiguous = false;
	m->next_off = off + bytes;
	for (uint64_t x = 0; x < bytes; x += 4096)     /* every page of the visit maps the page the buffer holds there */
		if (sdk + x != truth(m->base + off + x)) m->contiguous = false;
	m->covered += bytes;
	return true;
}

static struct model run(const struct ps5_balloon_group *groups, uint32_t count, uint64_t off, uint64_t len, int refuse_at, bool *ret)
{
	struct model m = { .base = off, .want_len = len, .contiguous = true, .next_off = 0, .refuse_at = refuse_at };
	g_groups = groups; g_count = count;
	*ret = ps5_balloon_visit_range(groups, count, off, len, visit, &m);
	return m;
}

int main(void)
{
	struct ps5_balloon_group g[8];
	bool ok;
	struct model m;

	memset(g, 0, sizeof(g));
	/* four groups, none adjacent in the SDK's memory: the shape of the failing 16 MiB buffer (1024 of them) */
	for (int i = 0; i < 4; i++) { g[i].taken = true; g[i].sdk_offset = (uint64_t)(100 + 7 * i) * G; }
	m = run(g, 4, 0, 4 * G, 0, &ok);
	CHECK(ok); CHECK(m.visits == 4); CHECK(m.covered == 4 * G); CHECK(m.contiguous);
	/* a sub-range starting inside the second group */
	m = run(g, 4, G + 4096 * 2, G + 4096 * 3, 0, &ok);
	CHECK(ok); CHECK(m.covered == G + 4096 * 3); CHECK(m.contiguous);
	/* adjacent groups coalesce into one SDK call */
	for (int i = 0; i < 4; i++) g[i].sdk_offset = (uint64_t)(50 + i) * G;
	m = run(g, 4, 0, 4 * G, 0, &ok);
	CHECK(ok); CHECK(m.visits == 1); CHECK(m.covered == 4 * G); CHECK(m.contiguous);
	/* a run entry (run_groups = 4) followed by two singles, one adjacent to the run, one not */
	memset(g, 0, sizeof(g));
	g[0].taken = true; g[0].run_groups = 4; g[0].sdk_offset = 200 * G;
	g[1].taken = true; g[1].sdk_offset = 204 * G;
	g[2].taken = true; g[2].sdk_offset = 300 * G;
	m = run(g, 3, 2 * G, 4 * G, 0, &ok);       /* the last 2 groups of the run, the adjacent single, the lone one */
	CHECK(ok); CHECK(m.visits == 2); CHECK(m.covered == 4 * G); CHECK(m.contiguous);
	m = run(g, 3, 0, 6 * G, 0, &ok);
	CHECK(ok); CHECK(m.visits == 2); CHECK(m.covered == 6 * G); CHECK(m.contiguous);
	/* a group not taken inside the range refuses; one outside does not matter */
	g[2].taken = false;
	m = run(g, 3, 0, 6 * G, 0, &ok);
	CHECK(!ok);
	m = run(g, 3, 0, 5 * G, 0, &ok);
	CHECK(ok); CHECK(m.covered == 5 * G);
	g[2].taken = true;
	/* the range leaves the buffer; empty range; no groups */
	m = run(g, 3, 0, 7 * G, 0, &ok); CHECK(!ok);
	m = run(g, 3, 6 * G, G, 0, &ok); CHECK(!ok);
	m = run(g, 3, 0, 0, 0, &ok); CHECK(!ok);
	CHECK(!ps5_balloon_visit_range(NULL, 0, 0, G, visit, &m));
	/* a visit that fails stops the walk and the failure is returned */
	m = run(g, 3, 0, 6 * G, 2, &ok);
	CHECK(!ok); CHECK(m.visits == 2);
	/* the 16 MiB buffer of the log: 1024 scattered groups */
	{
		static struct ps5_balloon_group big[1024];
		for (int i = 0; i < 1024; i++) { big[i].taken = true; big[i].sdk_offset = (uint64_t)(1000 + 3 * i) * G; }
		m = run(big, 1024, 0, 1024 * G, 0, &ok);
		CHECK(ok); CHECK(m.visits == 1024); CHECK(m.covered == 1024 * G); CHECK(m.contiguous);
	}
	printf("radv balloon PRT map: %d checks, %d failed\n", checks, failures);
	return failures != 0;
}
