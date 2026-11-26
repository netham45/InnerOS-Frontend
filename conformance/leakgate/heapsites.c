/* Allocation-site census for the leak gate (diagnosis only: LD_PRELOAD through `run.py --census`; the gate itself does not need it).
 *
 * Every malloc-family call of the process (the executable, virglrenderer, Mesa/Zink, the RADV model, libc users) is recorded with its call stack
 * (backtrace(), HEAPSITES_DEPTH frames, default 14) in a table of live allocations; free() removes the entry.  The live bytes/count per
 * stack ("site") are written by heapsites_dump(tag), which leakgate.c calls (weak symbol) after every settled measurement.  Stacks are written
 * as module-index + file offset: conformance/leakgate/sites_diff.py diffs two dumps and symbolises the growing stacks offline.
 *
 *   HEAPSITES_OUT=file [HEAPSITES_DEPTH=14]
 *
 * Nothing is printed from the hooks; the tables are mmap'd (never malloc), the hooks are re-entrancy guarded per thread. */
#define _GNU_SOURCE
#include <errno.h>
#include <execinfo.h>
#include <link.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

extern void *__libc_malloc(size_t);
extern void *__libc_calloc(size_t, size_t);
extern void *__libc_realloc(void *, size_t);
extern void *__libc_memalign(size_t, size_t);
extern void __libc_free(void *);

#define MAXD 24
#define NSITE (1u << 18)

struct site {
	uint64_t hash;
	int64_t live_bytes, live_count;
	uint64_t allocs;
	uint32_t depth;
	void *pc[MAXD];
};
struct live {
	uintptr_t ptr; /* 0 empty, 1 tombstone */
	uint32_t site;
	uint32_t pad;
	uint64_t size;
};

static atomic_flag lock = ATOMIC_FLAG_INIT;
static struct site *sites;
static struct live *tab;
static size_t tab_n, tab_used; /* slots, non-empty slots (live + tombstones) */
static size_t live_entries;
static unsigned depth_cfg = 14;
static int ready; /* 0 not yet, 1 up */
static __thread int busy;

static void spin(void)
{
	while (atomic_flag_test_and_set_explicit(&lock, memory_order_acquire))
		;
}
static void unspin(void)
{
	atomic_flag_clear_explicit(&lock, memory_order_release);
}

static void *vm(size_t n)
{
	void *p = mmap(NULL, n, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	return p == MAP_FAILED ? NULL : p;
}

static void init(void)
{
	/* callers hold `lock` or run single-threaded at load */
	if (ready)
		return;
	const char *d = getenv("HEAPSITES_DEPTH");
	if (d && atoi(d) > 0 && atoi(d) <= MAXD)
		depth_cfg = (unsigned)atoi(d);
	sites = vm(sizeof(struct site) * NSITE);
	tab_n = 1u << 20;
	tab = vm(tab_n * sizeof(struct live));
	ready = sites && tab;
}

static size_t slot_of(uintptr_t p, size_t n)
{
	uint64_t h = (uint64_t)p * 0x9e3779b97f4a7c15ull;
	return (size_t)(h >> 20) & (n - 1);
}

static void tab_grow(void)
{
	size_t n = tab_n;
	if (live_entries * 2 > tab_n)
		n = tab_n * 2;
	struct live *nt = vm(n * sizeof(struct live));
	if (!nt)
		return;
	size_t used = 0;
	for (size_t i = 0; i < tab_n; i++)
		if (tab[i].ptr > 1) {
			size_t s = slot_of(tab[i].ptr, n);
			while (nt[s].ptr)
				s = (s + 1) & (n - 1);
			nt[s] = tab[i];
			used++;
		}
	munmap(tab, tab_n * sizeof(struct live));
	tab = nt;
	tab_n = n;
	tab_used = used;
}

static struct site *site_for(void **pcs, unsigned n, uint32_t *idx)
{
	uint64_t h = 1469598103934665603ull;
	for (unsigned i = 0; i < n; i++)
		h = (h ^ (uint64_t)(uintptr_t)pcs[i]) * 1099511628211ull;
	if (!h)
		h = 1;
	size_t s = (size_t)(h >> 7) & (NSITE - 1);
	for (size_t probe = 0; probe < NSITE; probe++, s = (s + 1) & (NSITE - 1)) {
		if (sites[s].hash == h) {
			*idx = (uint32_t)s;
			return &sites[s];
		}
		if (!sites[s].hash) {
			sites[s].hash = h;
			sites[s].depth = n;
			memcpy(sites[s].pc, pcs, n * sizeof(void *));
			*idx = (uint32_t)s;
			return &sites[s];
		}
	}
	return NULL;
}

static void record(void *p, size_t size)
{
	if (!p || busy)
		return;
	busy = 1;
	void *pcs[MAXD + 2];
	int n = backtrace(pcs, (int)depth_cfg + 2);
	/* drop the hook and its caller-in-this-file frames: pcs[0] is record(), pcs[1] the hook */
	unsigned skip = 2, cnt = n > (int)skip ? (unsigned)n - skip : 0;
	spin();
	if (!ready)
		init();
	if (ready) {
		if ((tab_used + 1) * 4 > tab_n * 3)
			tab_grow();
		uint32_t idx;
		struct site *st = site_for(pcs + skip, cnt, &idx);
		if (st) {
			size_t s = slot_of((uintptr_t)p, tab_n);
			while (tab[s].ptr > 1)
				s = (s + 1) & (tab_n - 1);
			if (!tab[s].ptr)
				tab_used++;
			tab[s].ptr = (uintptr_t)p;
			tab[s].site = idx;
			tab[s].size = size;
			live_entries++;
			st->live_bytes += (int64_t)size;
			st->live_count++;
			st->allocs++;
		}
	}
	unspin();
	busy = 0;
}

static void forget(void *p)
{
	if (!p || !ready)
		return;
	spin();
	size_t s = slot_of((uintptr_t)p, tab_n);
	for (size_t probe = 0; probe < tab_n && tab[s].ptr; probe++, s = (s + 1) & (tab_n - 1)) {
		if (tab[s].ptr == (uintptr_t)p) {
			struct site *st = &sites[tab[s].site];
			st->live_bytes -= (int64_t)tab[s].size;
			st->live_count--;
			tab[s].ptr = 1;
			live_entries--;
			break;
		}
	}
	unspin();
}

void *malloc(size_t n)
{
	void *p = __libc_malloc(n);
	record(p, n);
	return p;
}
void *calloc(size_t a, size_t b)
{
	void *p = __libc_calloc(a, b);
	record(p, a * b);
	return p;
}
void *realloc(void *old, size_t n)
{
	if (old)
		forget(old);
	void *p = __libc_realloc(old, n);
	if (p)
		record(p, n);
	else if (old && n)
		record(old, n); /* failed: the old block lives on (its old size is lost; harmless for a census) */
	return p;
}
void *memalign(size_t al, size_t n)
{
	void *p = __libc_memalign(al, n);
	record(p, n);
	return p;
}
void *aligned_alloc(size_t al, size_t n)
{
	void *p = __libc_memalign(al, n);
	record(p, n);
	return p;
}
int posix_memalign(void **out, size_t al, size_t n)
{
	void *p = __libc_memalign(al, n);
	if (!p)
		return ENOMEM;
	*out = p;
	record(p, n);
	return 0;
}
void free(void *p)
{
	forget(p);
	__libc_free(p);
}

struct modlist {
	FILE *f;
	int n;
};
static int dump_mod(struct dl_phdr_info *info, size_t size, void *data)
{
	(void)size;
	struct modlist *m = data;
	fprintf(m->f, "M %d %lx %s\n", m->n++, (unsigned long)info->dlpi_addr, info->dlpi_name && *info->dlpi_name ? info->dlpi_name : "(exe)");
	return 0;
}

struct modrange {
	uintptr_t lo, hi, base;
	int idx;
};

/* Writes every site with live bytes: `S live_bytes live_count allocs frame...`, frame = module-index:file-offset (hex), or a raw address. */
void heapsites_dump(const char *tag)
{
	const char *path = getenv("HEAPSITES_OUT");
	if (!path || !ready)
		return;
	busy = 1;
	struct site *copy = vm(sizeof(struct site) * NSITE);
	if (!copy) {
		busy = 0;
		return;
	}
	spin();
	memcpy(copy, sites, sizeof(struct site) * NSITE);
	size_t entries = live_entries;
	unspin();
	FILE *f = fopen(path, "a");
	if (!f) {
		munmap(copy, sizeof(struct site) * NSITE);
		busy = 0;
		return;
	}
	fprintf(f, "== %s live_entries=%zu\n", tag, entries);
	struct modlist ml = {f, 0};
	dl_iterate_phdr(dump_mod, &ml);
	/* module ranges (PT_LOAD spans) for address -> module/offset */
	struct modrange *mr = vm(sizeof(struct modrange) * 4096);
	size_t nm = 0;
	struct dl_iterate_ctx {
		struct modrange *mr;
		size_t *nm;
		int idx;
	} ctx = {mr, &nm, 0};
	int cb(struct dl_phdr_info * info, size_t size, void *data)
	{
		(void)size;
		struct dl_iterate_ctx *c = data;
		for (int i = 0; i < info->dlpi_phnum && *c->nm < 4096; i++)
			if (info->dlpi_phdr[i].p_type == PT_LOAD && (info->dlpi_phdr[i].p_flags & PF_X)) {
				c->mr[*c->nm] = (struct modrange){info->dlpi_addr + info->dlpi_phdr[i].p_vaddr,
								  info->dlpi_addr + info->dlpi_phdr[i].p_vaddr + info->dlpi_phdr[i].p_memsz, info->dlpi_addr, c->idx};
				(*c->nm)++;
			}
		c->idx++;
		return 0;
	}
	dl_iterate_phdr(cb, &ctx);
	for (size_t i = 0; i < NSITE; i++) {
		struct site *s = &copy[i];
		if (!s->hash || s->live_bytes <= 0)
			continue;
		fprintf(f, "S %lld %lld %llu", (long long)s->live_bytes, (long long)s->live_count, (unsigned long long)s->allocs);
		for (unsigned k = 0; k < s->depth; k++) {
			uintptr_t a = (uintptr_t)s->pc[k];
			size_t j;
			for (j = 0; j < nm; j++)
				if (a >= mr[j].lo && a < mr[j].hi)
					break;
			if (j < nm)
				fprintf(f, " %d:%lx", mr[j].idx, (unsigned long)(a - mr[j].base - 1)); /* return address - 1: inside the call */
			else
				fprintf(f, " ?:%lx", (unsigned long)a);
		}
		fputc('\n', f);
	}
	fclose(f);
	munmap(mr, sizeof(struct modrange) * 4096);
	munmap(copy, sizeof(struct site) * NSITE);
	busy = 0;
}
