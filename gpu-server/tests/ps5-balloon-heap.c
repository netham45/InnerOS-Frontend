/* cc -std=c11 -Wall -Wextra -Werror -o /tmp/ps5-balloon-heap gpu-server/tests/ps5-balloon-heap.c && /tmp/ps5-balloon-heap */
#include "../core/ps5_balloon_heap.h"
#include <assert.h>
#include <stdio.h>
#include <string.h>

#define G PS5_BALLOON_GROUP_BYTES
#define N 64u

/* The core and the SDK as one model: the guest owns a group until TAKE, the buffer's view exists between map and unmap, PUT needs the view gone. */
struct model {
    unsigned next, ready;                /* the core hands out groups 0..ready-1 in this order */
    uint64_t sdk[N];                     /* the SDK offset of each handed-out group */
    uint8_t guest_owns[N], view[N];      /* per group index in hand-out order */
    unsigned maps, unmaps, puts, gets;
    bool gpu_busy, unmap_fails, put_fails;
    unsigned taken_by_off[N];
};

static unsigned index_of(struct model *m, uint64_t off) { (void)m; return (unsigned)(off / G); }

static int take(void *opaque, struct ps5_balloon_group *g)
{
    struct model *m = opaque;
    if (m->next >= m->ready) return -EBUSY;
    const unsigned i = m->next++;
    assert(m->guest_owns[i]);
    m->guest_owns[i] = 0;
    m->gets++;
    *g = (struct ps5_balloon_group){.guest_off = (uint64_t)i * G, .epoch = 100 + i, .sdk_offset = m->sdk[i], .pa = 0x4000000 + (uint64_t)i * G};
    return 0;
}
static int map(void *opaque, void *va, uint64_t bytes, uint64_t sdk_offset)
{
    struct model *m = opaque;
    assert(va && bytes && bytes % G == 0);
    unsigned first = N;
    for (unsigned i = 0; i < N; i++) if (m->sdk[i] == sdk_offset && !m->guest_owns[i]) first = i;
    assert(first != N);
    for (uint64_t k = 0; k < bytes / G; k++) {
        assert(m->sdk[first + k] == sdk_offset + k * G);      /* a run is consecutive in the SDK */
        assert(!m->view[first + k] && !m->guest_owns[first + k]);
        m->view[first + k] = 1;
    }
    m->maps++;
    return 0;
}
static int unmap(void *opaque, void *va, uint64_t bytes)
{
    struct model *m = opaque;
    assert(va && bytes % G == 0 && !m->gpu_busy);
    if (m->unmap_fails) return -EIO;
    /* the run is named by its address: groups are in buffer order, so the first group of this run is (va - base) / G */
    extern uint8_t *g_base;
    const unsigned first = (unsigned)(((uint8_t *)va - g_base) / G);
    for (uint64_t k = 0; k < bytes / G; k++) {
        assert(m->view[first + k]);
        m->view[first + k] = 0;
    }
    m->unmaps++;
    return 0;
}
static int put(void *opaque, uint64_t guest_off, uint64_t epoch)
{
    struct model *m = opaque;
    const unsigned i = index_of(m, guest_off);
    assert(epoch == 100 + i && !m->view[i] && !m->guest_owns[i] && !m->gpu_busy);
    if (m->put_fails) return -EBUSY;
    m->guest_owns[i] = 1;
    m->puts++;
    return 0;
}
uint8_t *g_base;

struct retry_bo {
    struct ps5_balloon_retry_node node;
    bool refuse;
    unsigned attempts;
};
static bool retire_bo(struct ps5_balloon_retry_node *node, void *opaque)
{
    struct retry_bo *bo = (struct retry_bo *)node;
    unsigned *retired = opaque;
    bo->attempts++;
    if (bo->refuse) return false;
    (*retired)++;
    return true;
}

static void fresh(struct model *m, unsigned ready)
{
    memset(m, 0, sizeof(*m));
    m->ready = ready;
    for (unsigned i = 0; i < N; i++) {
        m->guest_owns[i] = 1;
        /* groups 0-3 are one run, 4-5 another, 6 alone, 7-10 consecutive again, the rest scattered */
        m->sdk[i] = i < 4 ? 0x2000000 + i * G : i < 6 ? 0x6000000 + (i - 4) * G : i == 6 ? 0x9000000 :
                    i < 11 ? 0xa000000 + (i - 7) * G : 0x20000000 + (uint64_t)i * 3 * G;
    }
}

/* A run: one take_run entry of n consecutive groups, one map, one unmap, one put_run; the entry's bytes are the run's. */
struct runmodel { unsigned takes, maps, unmaps, puts; uint64_t last_map_bytes, last_unmap_bytes, put_off, put_epoch; uint32_t put_groups; bool refuse_take, put_fails; };
static int take_run(void *opaque, struct ps5_balloon_group *g, uint32_t groups)
{
    struct runmodel *m = opaque;
    if (m->refuse_take) return -EBUSY;
    m->takes++;
    g->guest_off = 40 * G; g->epoch = 7; g->sdk_offset = 0x30000000; g->pa = 0x5000000;
    assert(g->run_groups == groups);
    return 0;
}
static int put_run(void *opaque, uint64_t off, uint32_t groups, uint64_t epoch)
{
    struct runmodel *m = opaque;
    if (m->put_fails) return -EBUSY;
    m->puts++; m->put_off = off; m->put_groups = groups; m->put_epoch = epoch;
    return 0;
}
static int run_map(void *opaque, void *va, uint64_t bytes, uint64_t sdk_offset) { struct runmodel *m = opaque; assert(va && sdk_offset == 0x30000000); m->maps++; m->last_map_bytes = bytes; return 0; }
static int run_unmap(void *opaque, void *va, uint64_t bytes) { struct runmodel *m = opaque; assert(va); m->unmaps++; m->last_unmap_bytes = bytes; return 0; }
static int run_put(void *opaque, uint64_t off, uint64_t epoch) { (void)opaque; (void)off; (void)epoch; assert(!"a run is returned by put_run, never put"); return 0; }

static void test_run(void)
{
    static uint8_t area[N * G];
    struct runmodel m = {0};
    struct ps5_balloon_ops ops = {.take = 0, .map = run_map, .unmap = run_unmap, .put = run_put, .opaque = &m, .take_run = take_run, .put_run = put_run};
    struct ps5_balloon_group g;

    memset(&g, 0, sizeof(g));
    assert(ps5_balloon_extent_bytes(&g) == G);
    /* 40 consecutive groups (640 KiB): one take, one map of the whole run, one unmap, one put_run with the run's first offset, count and epoch. */
    assert(ps5_balloon_take_run(&ops, &g, 40, area) == 0 && g.taken && g.run_groups == 40 && g.va == area && m.takes == 1);
    assert(ps5_balloon_extent_bytes(&g) == 40 * G);
    assert(ps5_balloon_map_many(&ops, &g, 1) == 0 && g.mapped && m.maps == 1 && m.last_map_bytes == 40 * G);
    assert(ps5_balloon_retire_many(&ops, &g, 1, false) == -EBUSY && m.unmaps == 0 && m.puts == 0);
    m.put_fails = true;
    assert(ps5_balloon_retire_many(&ops, &g, 1, true) == -EBUSY && m.unmaps == 1 && m.last_unmap_bytes == 40 * G && !g.mapped && g.taken);   /* the view is gone, the loan stays */
    m.put_fails = false;
    assert(ps5_balloon_retire_many(&ops, &g, 1, true) == 0 && m.unmaps == 1 && m.puts == 1 && m.put_off == 40 * G && m.put_groups == 40 && m.put_epoch == 7 && !g.taken);
    assert(ps5_balloon_retire_many(&ops, &g, 1, true) == 0 && m.puts == 1);                                  /* idempotent */
    /* No run of that many groups: nothing taken, nothing to retire; a core without runs is refused up front. */
    memset(&g, 0, sizeof(g));
    m.refuse_take = true;
    assert(ps5_balloon_take_run(&ops, &g, 40, area) == -EBUSY && !g.taken && g.run_groups == 0);
    assert(ps5_balloon_retire_many(&ops, &g, 1, true) == 0 && m.puts == 1);
    ops.take_run = 0;
    assert(ps5_balloon_take_run(&ops, &g, 40, area) == -EINVAL);
}

/* A buffer taken 2 MiB at a time: one entry, one SDK map and one return per block; the rest, and everything once the balloon has no run, group by group. */
struct blockmodel { unsigned runs_left, run_takes, gets, maps, puts, put_runs; uint64_t mapped; };
static int block_take_run(void *opaque, struct ps5_balloon_group *g, uint32_t groups)
{
    struct blockmodel *m = opaque;
    assert(groups == PS5_BALLOON_BLOCK_GROUPS && g->run_groups == groups);
    if (!m->runs_left) return -EBUSY;
    m->runs_left--;
    const uint64_t at = ++m->run_takes;
    g->guest_off = at << 30; g->epoch = at; g->sdk_offset = at << 30; g->pa = at << 30;
    return 0;
}
static int block_take(void *opaque, struct ps5_balloon_group *g)
{
    struct blockmodel *m = opaque;
    const uint64_t at = ++m->gets;
    *g = (struct ps5_balloon_group){.guest_off = at * G, .epoch = at, .sdk_offset = at * 3 * G, .pa = at * G};
    return 0;
}
static int block_map(void *opaque, void *va, uint64_t bytes, uint64_t sdk) { struct blockmodel *m = opaque; (void)va; (void)sdk; m->maps++; m->mapped += bytes; return 0; }
static int block_unmap(void *opaque, void *va, uint64_t bytes) { struct blockmodel *m = opaque; (void)va; m->mapped -= bytes; return 0; }
static int block_put(void *opaque, uint64_t off, uint64_t epoch) { struct blockmodel *m = opaque; (void)off; (void)epoch; m->puts++; return 0; }
static int block_put_run(void *opaque, uint64_t off, uint32_t groups, uint64_t epoch)
{
    struct blockmodel *m = opaque;
    (void)off; (void)epoch; assert(groups == PS5_BALLOON_BLOCK_GROUPS);
    m->put_runs++;
    return 0;
}

static void test_blocks(void)
{
    static uint8_t area[1];                            /* addresses only */
    static struct ps5_balloon_group groups[1024];
    struct blockmodel m = {.runs_left = 100};
    struct ps5_balloon_ops ops = {.take = block_take, .map = block_map, .unmap = block_unmap, .put = block_put, .opaque = &m,
                                  .take_run = block_take_run, .put_run = block_put_run};
    uint32_t entries, taken;

    /* 8 MiB and 5 groups: four block entries and five single groups. */
    memset(groups, 0, sizeof(groups));
    assert(ps5_balloon_take_blocks(&ops, groups, 517, area, &entries, &taken) == 0 && entries == 9 && taken == 517 && m.run_takes == 4 && m.gets == 5);
    assert(groups[1].va == area + 128 * G && groups[4].va == area + 512 * G);
    assert(ps5_balloon_map_many(&ops, groups, entries) == 0 && m.maps == 9 && m.mapped == 517 * G);
    assert(ps5_balloon_retire_many(&ops, groups, entries, true) == 0 && m.mapped == 0 && m.put_runs == 4 && m.puts == 5);

    /* One run left: the rest comes group by group, and is all returned. */
    m = (struct blockmodel){.runs_left = 1};
    memset(groups, 0, sizeof(groups));
    assert(ps5_balloon_take_blocks(&ops, groups, 384, area, &entries, &taken) == 0 && entries == 257 && taken == 384 && m.gets == 256);
    assert(ps5_balloon_map_many(&ops, groups, entries) == 0 && ps5_balloon_retire_many(&ops, groups, entries, true) == 0 && m.put_runs == 1 && m.puts == 256);

    /* A core without runs. */
    ops.take_run = 0;
    m = (struct blockmodel){0};
    memset(groups, 0, sizeof(groups));
    assert(ps5_balloon_take_blocks(&ops, groups, 130, area, &entries, &taken) == 0 && entries == 130 && m.gets == 130);
}

int main(void)
{
    static uint8_t area[N * G];
    struct ps5_balloon_group groups[N];
    struct model m;
    uint32_t taken = 0;

    g_base = area;
    test_blocks();
    assert(ps5_balloon_group_count(G + 4096) == 2 && ps5_balloon_group_count(G) == 1 && ps5_balloon_group_count(32u << 20) == 2048);

    /* A buffer of 12 groups: taken one by one, mapped in runs (0-3, 4-5, 6, 7-10, 11), unmapped in one call, returned one by one. */
    fresh(&m, N);
    struct ps5_balloon_ops ops = {.take = take, .map = map, .unmap = unmap, .put = put, .opaque = &m};
    memset(groups, 0, sizeof(groups));
    assert(ps5_balloon_take_many(&ops, groups, 12, area, &taken) == 0 && taken == 12 && m.gets == 12);
    for (unsigned i = 0; i < 12; i++) assert(groups[i].va == area + i * G && groups[i].taken && !groups[i].mapped);
    assert(ps5_balloon_map_many(&ops, groups, 12) == 0);
    assert(m.maps == 5);                                         /* not 12 */
    for (unsigned i = 0; i < 12; i++) assert(groups[i].mapped && m.view[i]);
    /* GPU use, then the marker has not passed: nothing may be unmapped or returned. */
    m.gpu_busy = true;
    assert(ps5_balloon_retire_many(&ops, groups, 12, false) == -EBUSY && m.unmaps == 0 && m.puts == 0);
    m.gpu_busy = false;
    /* A refused unmap keeps the views and returns nothing; a refused PUT keeps the token; both retry. */
    m.unmap_fails = true;
    assert(ps5_balloon_retire_many(&ops, groups, 12, true) == -EIO && m.puts == 0);
    for (unsigned i = 0; i < 12; i++) assert(groups[i].mapped && groups[i].taken && m.view[i]);
    m.unmap_fails = false;
    m.put_fails = true;
    assert(ps5_balloon_retire_many(&ops, groups, 12, true) == -EBUSY);
    assert(m.unmaps == 1 && m.puts == 0);                        /* one call unmapped the whole contiguous buffer */
    for (unsigned i = 0; i < 12; i++) assert(!groups[i].mapped && groups[i].taken && !m.view[i]);
    m.put_fails = false;
    assert(ps5_balloon_retire_many(&ops, groups, 12, true) == 0 && m.puts == 12);
    for (unsigned i = 0; i < 12; i++) assert(!groups[i].taken && m.guest_owns[i]);
    assert(ps5_balloon_retire_many(&ops, groups, 12, true) == 0 && m.puts == 12);   /* idempotent */

    /* Not enough groups ready: the take stops, what was taken is retired, nothing leaks. */
    fresh(&m, 5);
    memset(groups, 0, sizeof(groups));
    assert(ps5_balloon_take_many(&ops, groups, 12, area, &taken) == -EBUSY && taken == 5);
    assert(ps5_balloon_retire_many(&ops, groups, 12, true) == 0 && m.puts == 5 && m.unmaps == 0);
    for (unsigned i = 0; i < 5; i++) assert(m.guest_owns[i]);

    /* A group that fails the alignment checks is refused after TAKE, and is still returned. */
    fresh(&m, N);
    memset(groups, 0, sizeof(groups));
    m.sdk[1] += 4096;
    assert(ps5_balloon_take_many(&ops, groups, 4, area, &taken) == -EINVAL && taken == 2);
    assert(ps5_balloon_retire_many(&ops, groups, 4, true) == 0 && m.puts == 2);

    /* A permanently refusing loan moves to the separate retry list. It cannot hold up a completed ordinary BO or keep a cap loop spinning. */
    struct retry_bo stuck = {.refuse = true}, following = {0};
    stuck.node.next = &following.node;
    unsigned retired_bos = 0;
    struct ps5_balloon_retry_node *retry = ps5_balloon_retry_visit(&stuck.node, retire_bo, &retired_bos);
    assert(retry == &stuck.node && !retry->next);
    assert(retired_bos == 1 && following.attempts == 1 && stuck.attempts == 1);
    for (unsigned i = 0; i < 100; i++)
        retry = ps5_balloon_retry_visit(retry, retire_bo, &retired_bos);
    assert(retry == &stuck.node && retired_bos == 1 && stuck.attempts == 101);
    stuck.refuse = false;
    assert(!ps5_balloon_retry_visit(retry, retire_bo, &retired_bos));
    assert(retired_bos == 2);
    test_run();
    puts("PS5_BALLOON_HEAP PASS: many-group take/map in SDK runs, one-call unmap, marker-gated return, refused unmap/PUT retained, partial take rolled back, a run is one take / map / unmap / put_run");
    return 0;
}
