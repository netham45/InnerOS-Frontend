/* vkr 0217, descriptor updates that wait for their lines, on a real ring thread (with and without stream workers) fed by a guest-like producer.  Random traffic of updates, allocations,
 * pool resets and commands the run leaves to the generated decoder, in bursts and with pauses.  The fake driver checks, in each of its calls, what the guest was promised:
 *  - updates reach the driver in the order they were sent, with the native handles and values that were sent;
 *  - every other command but an allocation of one set finds all updates before it done, and allocations and resets keep their own order;
 *  - the head the guest can read never passes a command that has not finished.
 * Then: a command with a wrong ID makes the context fatal, with everything before it done, nothing after it, and the head at its start. */
#include <assert.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "venus_metrics.h"
#include "vkr_context.h"
#include "vkr_descriptor_set.h"
#include "vkr_device.h"
#include "vkr_ring.h"

enum { CTRL = 192, RING = 128 * 1024, EXTRA = 64, REPLY = 4096, COMMANDS = 60000, POOLS = 6, POOL_SETS = 40, EACH = 300 };
enum { DEVICE = 513, POOL = 700, LAYOUT = 900, BUFFER = 20000, SAMPLER = 40000, IMAGE = 60000, VIEW = 80000, NATIVE = 1 << 28 };
enum kind { UPDATE, ALLOCATE, ALLOCATE_TWO, RESET };

struct expect { enum kind kind; uint32_t start, updates_before; uint64_t hash; };
/* What was sent, in order: updates, and the others. */
static struct expect *of[2];
static atomic_uint sent[2], done[2]; /* the guest thread and the ring thread look at both */
static atomic_uint *head;

static uint32_t rng;
static unsigned rnd(unsigned n)
{
    rng ^= rng << 13;
    rng ^= rng >> 17;
    rng ^= rng << 5;
    return rng % n;
}
static void mix(uint64_t *h, uint64_t v) { *h = (*h ^ v) * UINT64_C(0x9e3779b97f4a7c15); *h ^= *h >> 29; }

/* ---- the driver ---- */
static void finished_before(uint32_t start)
{
    assert((int32_t)(atomic_load_explicit(head, memory_order_acquire) - start) <= 0);
}
static void other(enum kind kind, uint64_t hash)
{
    assert(done[1] < sent[1]);
    const struct expect *e = &of[1][done[1]];
    assert(e->kind == kind && e->hash == hash);
    finished_before(e->start);
    if (kind == ALLOCATE) assert(done[0] <= e->updates_before);
    else assert(done[0] == e->updates_before);
    done[1]++;
}
static uint64_t native_sets;
static VKAPI_ATTR VkResult VKAPI_CALL fake_alloc(VkDevice dev, const VkDescriptorSetAllocateInfo *info, VkDescriptorSet *sets)
{
    uint64_t h = 1;
    mix(&h, (uintptr_t)dev);
    mix(&h, (uint64_t)info->descriptorPool);
    for (uint32_t i = 0; i < info->descriptorSetCount; i++) {
        mix(&h, (uint64_t)info->pSetLayouts[i]);
        sets[i] = (VkDescriptorSet)(uintptr_t)(NATIVE + 64 * ++native_sets);
    }
    other(info->descriptorSetCount == 1 ? ALLOCATE : ALLOCATE_TWO, h);
    return VK_SUCCESS;
}
static VKAPI_ATTR VkResult VKAPI_CALL fake_reset(VkDevice dev, VkDescriptorPool pool, VkDescriptorPoolResetFlags flags)
{
    other(RESET, (uint64_t)pool);
    return VK_SUCCESS;
}
static VKAPI_ATTR void VKAPI_CALL fake_update(VkDevice dev, uint32_t writes, const VkWriteDescriptorSet *w, uint32_t copies, const VkCopyDescriptorSet *c)
{
    uint64_t h = 2;
    mix(&h, (uintptr_t)dev);
    assert(!copies);
    for (; writes--; w++) {
        mix(&h, (uint64_t)w->dstSet);
        mix(&h, (uint64_t)w->dstBinding << 32 | w->descriptorCount);
        mix(&h, w->descriptorType);
        for (uint32_t i = 0; i < w->descriptorCount; i++) {
            if (w->pImageInfo) {
                mix(&h, (uint64_t)w->pImageInfo[i].sampler);
                mix(&h, (uint64_t)w->pImageInfo[i].imageView);
            } else if (w->pBufferInfo) {
                mix(&h, (uint64_t)w->pBufferInfo[i].buffer);
                mix(&h, w->pBufferInfo[i].offset);
            } else {
                mix(&h, (uint64_t)w->pTexelBufferView[i]);
            }
        }
    }
    assert(done[0] < sent[0] && of[0][done[0]].hash == h);
    finished_before(of[0][done[0]].start);
    if (h % 16 == 0) /* a slow one: the ring thread runs ahead */
        for (unsigned i = 0; i < 100; i++) __builtin_ia32_pause();
    done[0]++;
}

/* ---- the guest ---- */
static uint8_t wire[64 * 1024];
static size_t len;
static void u32(uint32_t v) { memcpy(wire + len, &v, 4); len += 4; }
static void u64(uint64_t v) { memcpy(wire + len, &v, 8); len += 8; }

static uint64_t next_id, next_native;
static struct { uint64_t id[POOL_SETS], native[POOL_SETS]; unsigned count; } pools[POOLS];
static uint32_t cur;

static void note(enum kind kind, uint64_t hash)
{
    const unsigned k = kind != UPDATE;
    of[k][sent[k]] = (struct expect){ .kind = kind, .start = cur, .updates_before = sent[0], .hash = hash };
    sent[k]++;
}
static uint64_t object(uint64_t *h, uint64_t base)
{
    const uint64_t id = base + rnd(EACH);
    mix(h, NATIVE + id * 64);
    return id;
}
static void allocate(unsigned pool, unsigned count)
{
    uint64_t h = 1;
    mix(&h, 13);
    mix(&h, NATIVE + (POOL + pool) * 64);
    u32(VK_COMMAND_TYPE_vkAllocateDescriptorSets_EXT); u32(0);
    u64(DEVICE);
    u64(1); u32(VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO); u64(0); u64(POOL + pool); u32(count);
    u64(count);
    for (unsigned i = 0; i < count; i++) { u64(LAYOUT); mix(&h, NATIVE + LAYOUT * 64); }
    u64(count);
    for (unsigned i = 0; i < count; i++) {
        const unsigned at = pools[pool].count++;
        u64(pools[pool].id[at] = next_id++);
        pools[pool].native[at] = NATIVE + 64 * ++next_native;
    }
    note(count == 1 ? ALLOCATE : ALLOCATE_TWO, h);
}
static void update(unsigned pool, unsigned writes, unsigned most)
{
    uint64_t h = 2;
    mix(&h, 13);
    unsigned set = rnd(pools[pool].count);
    u32(VK_COMMAND_TYPE_vkUpdateDescriptorSets_EXT); u32(0);
    u64(DEVICE); u32(writes); u64(writes);
    for (unsigned i = 0; i < writes; i++) {
        if (!rnd(6)) set = rnd(pools[pool].count);
        const unsigned what = rnd(3), count = 1 + rnd(most), binding = rnd(16);
        const VkDescriptorType type = what == 0 ? VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER : what == 1 ? VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER : VK_DESCRIPTOR_TYPE_UNIFORM_TEXEL_BUFFER;
        u32(VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET); u64(0); u64(pools[pool].id[set]); u32(binding); u32(0); u32(count); u32(type);
        mix(&h, pools[pool].native[set]);
        mix(&h, (uint64_t)binding << 32 | count);
        mix(&h, type);
        u64(what == 0 ? count : 0);
        for (unsigned j = 0; what == 0 && j < count; j++) { u64(object(&h, SAMPLER)); u64(object(&h, IMAGE)); u32(VK_IMAGE_LAYOUT_GENERAL); }
        u64(what == 1 ? count : 0);
        for (unsigned j = 0; what == 1 && j < count; j++) { u64(object(&h, BUFFER)); const uint64_t offset = rnd(1 << 20); mix(&h, offset); u64(offset); u64(256); }
        u64(what == 2 ? count : 0);
        for (unsigned j = 0; what == 2 && j < count; j++) u64(object(&h, VIEW));
    }
    u32(0); u64(0);
    note(UPDATE, h);
}

static double now_ms(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return t.tv_sec * 1e3 + t.tv_nsec * 1e-6;
}
static void put(uint8_t *mem)
{
    const double t0 = now_ms();
    while (cur + len - atomic_load_explicit(head, memory_order_acquire) > RING) {
        __builtin_ia32_pause();
        assert(now_ms() - t0 < 20000 && "the guest never got ring space");
    }
    const size_t off = cur & (RING - 1), first = off + len <= RING ? len : RING - off;
    memcpy(mem + CTRL + off, wire, first);
    memcpy(mem + CTRL, wire + first, len - first);
    cur += len;
    len = 0;
    atomic_store_explicit((atomic_uint *)(mem + 64), cur, memory_order_release);
}

static void add(struct vkr_context *c, void *object, uint64_t id, VkObjectType type)
{
    struct vkr_object *o = object;
    *o = (struct vkr_object){ .id = id, .type = type, .handle.u64 = NATIVE + id * 64 };
    vkr_context_add_object(c, o);
}

static void run(unsigned streams, unsigned opts, uint32_t seed, bool wrong)
{
    char profile[32];
    snprintf(profile, sizeof(profile), "0 0 0 0 %u", streams);
    setenv("PS5WL_VENUS_PROFILE", profile, 1);
    venus_profile_start();
    venus_ring_opts = opts;
    rng = seed;
    cur = sent[0] = sent[1] = done[0] = done[1] = 0;
    native_sets = next_native = 0;
    next_id = 1000000;
    memset(pools, 0, sizeof(pools));

    struct vkr_context *c = calloc(1, sizeof(*c));
    assert(c);
    c->ctx_id = 45;
    c->stream_workers = venus_stream_workers(c->ctx_id);
    assert(mtx_init(&c->object_mutex, mtx_plain) == thrd_success && mtx_init(&c->resource_mutex, mtx_plain) == thrd_success);
    assert(mtx_init(&c->lane_guard, mtx_plain) == thrd_success && mtx_init(&c->wait_ring.mutex, mtx_plain) == thrd_success);
    assert(cnd_init(&c->wait_ring.cond) == thrd_success);
    list_inithead(&c->rings);
    assert(vkr_object_table_init(&c->object_table) && vkr_object_table_init(&c->set_table));
    c->resource_table = _mesa_hash_table_create(NULL, _mesa_hash_u32, _mesa_key_u32_equal);
    assert(c->resource_table && vkr_cs_decoder_init(&c->decoder, c) == thrd_success);
    c->dispatch.data = c;
    c->dispatch.decoder = (struct vn_cs_decoder *)&c->decoder;
    vkr_context_init_descriptor_pool_dispatch(c);
    vkr_context_init_descriptor_set_dispatch(c);
    struct vkr_device dev = { .base = { .id = DEVICE, .type = VK_OBJECT_TYPE_DEVICE, .handle.device = (VkDevice)(uintptr_t)13 },
        .proc_table = { .AllocateDescriptorSets = fake_alloc, .ResetDescriptorPool = fake_reset, .UpdateDescriptorSets = fake_update } };
    assert(mtx_init(&dev.object_mutex, mtx_plain) == thrd_success);
    list_inithead(&dev.objects);
    vkr_context_add_object(c, &dev.base);
    static struct vkr_object objects[4][EACH], layout;
    static struct vkr_descriptor_pool pool[POOLS];
    memset(pool, 0, sizeof(pool));
    add(c, &layout, LAYOUT, VK_OBJECT_TYPE_DESCRIPTOR_SET_LAYOUT);
    for (unsigned i = 0; i < POOLS; i++) add(c, &pool[i], POOL + i, VK_OBJECT_TYPE_DESCRIPTOR_POOL);
    for (unsigned i = 0; i < EACH; i++) {
        add(c, &objects[0][i], BUFFER + i, VK_OBJECT_TYPE_BUFFER);
        add(c, &objects[1][i], SAMPLER + i, VK_OBJECT_TYPE_SAMPLER);
        add(c, &objects[2][i], IMAGE + i, VK_OBJECT_TYPE_IMAGE_VIEW);
        add(c, &objects[3][i], VIEW + i, VK_OBJECT_TYPE_BUFFER_VIEW);
    }

    const size_t total = CTRL + RING + EXTRA + REPLY;
    uint8_t *mem = aligned_alloc(4096, (total + 4095) & ~4095ul);
    assert(mem);
    memset(mem, 0, total);
    struct vkr_resource memory = { .res_id = 1, .fd_type = VIRGL_RESOURCE_FD_SHM, .u.data = mem, .size = total };
    assert(_mesa_hash_table_insert(c->resource_table, &memory.res_id, &memory));
    struct vkr_ring_layout rl = { .resource = &memory, .head = { 0, 4 }, .tail = { 64, 68 }, .status = { 128, 132 },
        .buffer = { CTRL, CTRL + RING }, .extra = { CTRL + RING, CTRL + RING + EXTRA } };
    struct vkr_ring *ring = vkr_ring_create(&rl, c, UINT64_C(1) << 40);
    assert(ring);
    ring->id = 7;
    list_add(&ring->head, &c->rings);
    vkr_cs_encoder_set_stream(&ring->encoder, &memory, CTRL + RING + EXTRA, REPLY);
    head = (atomic_uint *)mem;
    vkr_ring_start(ring);
    assert(ring->started);

    const unsigned commands = wrong ? 200 + rnd(200) : COMMANDS;
    unsigned burst = 0;
    for (unsigned i = 0; i < commands; i++) {
        const unsigned p = rnd(POOLS), what = rnd(100);
        if (pools[p].count + 2 > POOL_SETS || what == 0) {
            u32(VK_COMMAND_TYPE_vkResetDescriptorPool_EXT); u32(0); u64(DEVICE); u64(POOL + p); u32(0);
            pools[p].count = 0;
            note(RESET, NATIVE + (POOL + p) * 64);
        } else if (!pools[p].count || what < 35) {
            allocate(p, what == 1 ? 2 : 1);
        } else if (what < 37) {
            update(p, 17 + rnd(30), 1); /* more writes than the run holds */
        } else if (what < 39) {
            update(p, 2, 40);           /* more descriptors */
        } else {
            update(p, 1 + rnd(9), 1 + rnd(3));
        }
        put(mem);
        if (burst) { burst--; continue; }
        if (rnd(3)) { burst = rnd(200); continue; }
        const double until = now_ms() + rnd(4) * 0.0004;
        while (now_ms() < until) __builtin_ia32_pause();
    }

    if (wrong) { /* one write that names a buffer nobody made, and commands behind it */
        if (!pools[0].count) {
            allocate(0, 1);
            put(mem);
        }
        const uint32_t start = cur;
        const unsigned updates = sent[0];
        u32(VK_COMMAND_TYPE_vkUpdateDescriptorSets_EXT); u32(0); u64(DEVICE); u32(1); u64(1);
        u32(VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET); u64(0); u64(pools[0].id[0]); u32(0); u32(0); u32(1); u32(VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER);
        u64(0); u64(1); u64(BUFFER + EACH); u64(0); u64(256); u64(0); u32(0); u64(0);
        for (unsigned i = rnd(20); i--;) update(0, 1, 1);
        put(mem);
        const double t0 = now_ms();
        while (!(atomic_load((atomic_uint *)(mem + 128)) & VK_RING_STATUS_FATAL_BIT_MESA)) assert(now_ms() - t0 < 5000);
        assert(done[0] == updates && atomic_load(head) == start);
    } else {
        const double t0 = now_ms();
        while (atomic_load(head) != cur) assert(now_ms() - t0 < 5000);
        assert(done[0] == sent[0] && done[1] == sent[1] && !vkr_context_get_fatal(c));
        printf("  streams=%u opts=%x: %u updates, %u allocations and resets\n", streams, opts, done[0], done[1]);
    }
    assert(vkr_ring_stop(ring));
    vkr_cs_encoder_fini(&ring->encoder);
    vkr_ring_destroy(ring);
}

int main(void)
{
    of[0] = calloc(COMMANDS + 64, sizeof(struct expect));
    of[1] = calloc(COMMANDS + 64, sizeof(struct expect));
    assert(of[0] && of[1]);
    for (unsigned streams = 0; streams <= 3; streams += 3) {
        run(streams, 0, 0x2545f491, false);
        run(streams, VENUS_RING_NO_LAZY_HEAD, 0x1234567, false);
        run(streams, VENUS_RING_INPLACE, 0x7654321, false);
        for (unsigned i = 0; i < 20; i++) run(streams, 0, 0x9999 + i * 77, true);
    }
    printf("ok\n");
    return 0;
}
