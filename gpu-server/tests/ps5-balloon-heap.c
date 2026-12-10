/* cc -std=c11 -Wall -Wextra -Werror -o /tmp/ps5-balloon-heap gpu-server/tests/ps5-balloon-heap.c && /tmp/ps5-balloon-heap */
#include "../core/ps5_balloon_heap.h"
#include <assert.h>
#include <stdio.h>
#include <string.h>

struct model {
    unsigned calls;
    bool guest_owns, gpu_busy, mapped, unmap_fails;
    uint64_t sdk_offset, guest_off, epoch;
    uint8_t cpu[PS5_BALLOON_GROUP_BYTES], gpu[PS5_BALLOON_GROUP_BYTES];
};

enum { TAKE = 1, MAP = 2, GPU = 3, RETIRE = 4, UNMAP = 5, PUT = 6 };
static int take(void *opaque, struct ps5_balloon_group *g)
{
    struct model *m = opaque;
    assert(m->guest_owns && !m->mapped);
    m->calls = m->calls * 10 + TAKE;
    m->guest_owns = false;
    *g = (struct ps5_balloon_group){.guest_off = m->guest_off, .epoch = m->epoch,
        .sdk_offset = m->sdk_offset, .pa = UINT64_C(0x400000)};
    return 0;
}
static int map(void *opaque, void *va, uint64_t sdk_offset)
{
    struct model *m = opaque;
    assert(va && sdk_offset == m->sdk_offset && !m->guest_owns && !m->mapped);
    m->mapped = true;
    m->calls = m->calls * 10 + MAP;
    return 0;
}
static int unmap(void *opaque, void *va)
{
    struct model *m = opaque;
    assert(va && m->mapped && !m->gpu_busy);
    if (m->unmap_fails) return -EIO;
    m->mapped = false;
    m->calls = m->calls * 10 + UNMAP;
    return 0;
}
static int put(void *opaque, uint64_t guest_off, uint64_t epoch)
{
    struct model *m = opaque;
    assert(guest_off == m->guest_off && epoch == m->epoch);
    assert(!m->mapped && !m->guest_owns && !m->gpu_busy);
    m->guest_owns = true;
    m->calls = m->calls * 10 + PUT;
    return 0;
}
static void gpu_use(struct model *m)
{
    assert(m->mapped && !m->guest_owns);
    memcpy(m->gpu, m->cpu, sizeof(m->cpu)); /* GPU reads the lent mapping. */
    for (unsigned i = 0; i < sizeof(m->gpu); i++) m->gpu[i] ^= 0x5a;
    memcpy(m->cpu, m->gpu, sizeof(m->gpu)); /* GPU writes the lent mapping. */
    m->gpu_busy = true;
    m->calls = m->calls * 10 + GPU;
}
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

int main(void)
{
    assert(ps5_balloon_group_count(PS5_BALLOON_GROUP_BYTES + 4096) == 2);
    assert(ps5_balloon_group_count(PS5_BALLOON_GROUP_BYTES) == 1);
    struct model m = {.guest_owns = true, .guest_off = 0x8000, .epoch = 77,
        .sdk_offset = UINT64_C(0x2060000)};
    struct ps5_balloon_ops ops = {take, map, unmap, put, &m};
    struct ps5_balloon_group group = {0};
    memset(m.cpu, 0xa5, sizeof(m.cpu));
    assert(ps5_balloon_take_map(&ops, &group, m.cpu) == 0);
    gpu_use(&m);
    /* Mutant: reversing retire and return MUST fail without even an unmap. */
    assert(ps5_balloon_retire_return(&ops, &group, false) == -EBUSY);
    assert(m.calls == 123 && m.mapped && !m.guest_owns);
    m.gpu_busy = false;
    m.calls = m.calls * 10 + RETIRE;
    m.unmap_fails = true;
    assert(ps5_balloon_retire_return(&ops, &group, true) == -EIO);
    assert(m.mapped && !m.guest_owns && m.calls == 1234);
    m.unmap_fails = false;
    assert(ps5_balloon_retire_return(&ops, &group, true) == 0);
    assert(m.guest_owns && !m.mapped && !group.taken && m.calls == 123456);
    for (unsigned i = 0; i < sizeof(m.gpu); i++)
        assert(m.gpu[i] == (0xa5 ^ 0x5a) && m.cpu[i] == m.gpu[i]);
    /* A permanently refusing loan moves to the separate retry list. It
     * cannot hold up a completed ordinary BO or keep a cap loop spinning. */
    struct retry_bo stuck = {.refuse = true}, following = {0};
    stuck.node.next = &following.node;
    unsigned retired_bos = 0;
    struct ps5_balloon_retry_node *retry =
        ps5_balloon_retry_visit(&stuck.node, retire_bo, &retired_bos);
    assert(retry == &stuck.node && !retry->next);
    assert(retired_bos == 1 && following.attempts == 1 && stuck.attempts == 1);
    for (unsigned i = 0; i < 100; i++)
        retry = ps5_balloon_retry_visit(retry, retire_bo, &retired_bos);
    assert(retry == &stuck.node && retired_bos == 1 && stuck.attempts == 101);
    stuck.refuse = false;
    assert(!ps5_balloon_retry_visit(retry, retire_bo, &retired_bos));
    assert(retired_bos == 2);
    puts("PS5_BALLOON_HEAP PASS: take/map/use/retire/unmap/put; early-return and stuck-retire mutants blocked");
    return 0;
}
