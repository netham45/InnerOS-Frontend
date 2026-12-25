/* A guest and the main Venus ring, two threads on two cores: the real ring thread (vkr_ring.c: batches, head publication, stream workers) dispatching the real
 * descriptor handlers against a fake driver, fed by a producer that submits the way Mesa's vn_ring does (the encoder is the driver's generated one, ring-bench/enc.c:
 * vn_encode_vkResetDescriptorPool / vkAllocateDescriptorSets / vkUpdateDescriptorSets).
 *
 * The producer's submit is vn_ring_submit: load the head, wait while the command does not fit (that wait is a guest stall: counted and timed), copy the bytes into the
 * ring, store the tail with release.  Every SYNC_EVERY commands it also does vn_ring_wait_all (spin until the head has reached the tail), the latency of which is what the
 * ring's head publication costs a guest that waits for the ring.  WORK_NS of spin between commands models the guest's own encoding (the ring runs about 1.7 commands
 * a batch on the console when the guest, not the ring, is the slower side).
 *
 * usage: venus-ring-bench [seconds] [work_ns] [consumer_cpu] [producer_cpu] [sync_every]
 *   PIN=3000 pins 3000 directory entries with long-lived objects.
 *   RESN=3000 updates name 3000 resources at random (default: 8), COLD=1 flushes their table lines from every cache before each update (the console's per-lookup miss).
 *   WIDE=1 makes every update one of seven writes (three buffers, four combined image samplers), the size a game's heavy scene sends.
 *   FRAME=n sends n heavy frames of Shadow of the Tomb Raider instead, as recorded on the console (frame_commands), and prints what one takes; work_ns still paces the guest.
 *   With it RESET_NS=9500 stands for the frame's other commands, 1.8 ms on the console.
 *   PS5WL_VENUS_LAZY_HEAD=0 switches lazy head publication off (vkr 0167, the default is on), PS5WL_VENUS_RING_INPLACE=1 decoding in place on (vkr 0168, off).  NATIVE=1 spins the fake driver calls (1800/70/60 ns).
 * Prints one line "RESULT key=value ..."; the ring's own "gpud venus ring" line (batches, busy time) goes to stderr when the ring stops. */
#define _GNU_SOURCE
#include <assert.h>
#include <pthread.h>
#include <sched.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <x86intrin.h>
#include <emmintrin.h>

#include "venus_metrics.h"
#include "vkr_context.h"
#include "vkr_descriptor_set.h"
#include "vkr_device.h"
#include "vkr_ring.h"
#include "enc.h"

enum { RING_BYTES = 128 * 1024, HEAD_OFF = 0, TAIL_OFF = 64, STATUS_OFF = 128, BUFFER_OFF = 192, EXTRA_BYTES = 64, REPLY_BYTES = 4096 };
enum { POOLS = 306, ALL_POOLS = 570, SETS_PER_POOL = 14, UPD_PER_POOL = 22 };

static double ns_per_tsc;
static unsigned spin_reset, spin_alloc, spin_update;

static inline uint64_t now_tsc(void) { return __rdtsc(); }
static inline void spin_ns(unsigned ns)
{
    if (!ns) return;
    const uint64_t t0 = now_tsc(), n = (uint64_t)(ns / ns_per_tsc);
    while (now_tsc() - t0 < n) __builtin_ia32_pause();
}

static atomic_uintptr_t next_native = 1000;
static volatile unsigned sink;
static VKAPI_ATTR VkResult VKAPI_CALL fake_alloc(VkDevice dev, const VkDescriptorSetAllocateInfo *info, VkDescriptorSet *sets)
{
    spin_ns(spin_alloc);
    for (uint32_t i = 0; i < info->descriptorSetCount; i++) sets[i] = (VkDescriptorSet)atomic_fetch_add(&next_native, 1);
    return VK_SUCCESS;
}
static VKAPI_ATTR VkResult VKAPI_CALL fake_reset(VkDevice dev, VkDescriptorPool pool, VkDescriptorPoolResetFlags flags) { spin_ns(spin_reset); return VK_SUCCESS; }
static VKAPI_ATTR void VKAPI_CALL fake_update(VkDevice dev, uint32_t writes, const VkWriteDescriptorSet *w, uint32_t copies, const VkCopyDescriptorSet *c)
{
    spin_ns(spin_update);
    sink += writes;
}

static void calibrate(void)
{
    struct timespec a, b;
    clock_gettime(CLOCK_MONOTONIC, &a);
    const uint64_t t0 = now_tsc();
    do { clock_gettime(CLOCK_MONOTONIC, &b); } while ((b.tv_sec - a.tv_sec) * 1000000000LL + (b.tv_nsec - a.tv_nsec) < 200000000LL);
    const uint64_t t1 = now_tsc();
    ns_per_tsc = ((b.tv_sec - a.tv_sec) * 1e9 + (b.tv_nsec - a.tv_nsec)) / (double)(t1 - t0);
}

static void pin(int cpu)
{
    if (cpu < 0) return;
    cpu_set_t set;
    CPU_ZERO(&set);
    CPU_SET(cpu, &set);
    pthread_setaffinity_np(pthread_self(), sizeof(set), &set);
}

/* ---- the guest ---- */
struct guest {
    atomic_uint *head, *tail;
    uint8_t *buffer;
    uint32_t cur;
    unsigned work_ns, sync_every, cpu;
    double seconds;
    uint64_t commands, bytes, stalls, stall_ticks, stall_max_ticks, submit_ticks;
    uint64_t *sync_ticks;
    unsigned syncs;
    /* RESN > 8: the updates name RESN resources at random (the default is the 8 that every update named before), and with COLD=1 the producer flushes the object table's lines
     * of every ID an update names from all caches just before submitting it, so the ring finds each one in memory, as it does on the console (a lookup there costs ~110 ns). */
    unsigned resn;
    bool cold, wide;
    const struct vkr_object_table *table, *sets;
};

static void flush_id(const struct vkr_object_table *t, uint64_t id)
{
    const size_t d = vkr_object_table_dir_index(id);
    _mm_clflush(&t->dir[d]);
    const struct vkr_object_leaf *leaf = atomic_load_explicit(&t->dir[d], memory_order_relaxed);
    if (!leaf) return;
    _mm_clflush(leaf);
    _mm_clflush(&leaf->slots[id & (VKR_OT_LEAF_SLOTS - 1)]);
}

static void guest_submit(struct guest *g, const uint8_t *data, size_t n)
{
    const uint64_t t0 = now_tsc();
    uint32_t head = atomic_load_explicit(g->head, memory_order_acquire);
    if (g->cur + n - head > RING_BYTES) {
        const uint64_t s0 = now_tsc();
        do {
            __builtin_ia32_pause();
            head = atomic_load_explicit(g->head, memory_order_acquire);
        } while (g->cur + n - head > RING_BYTES);
        const uint64_t s = now_tsc() - s0;
        g->stalls++;
        g->stall_ticks += s;
        if (s > g->stall_max_ticks) g->stall_max_ticks = s;
    }
    const size_t off = g->cur & (RING_BYTES - 1);
    if (off + n <= RING_BYTES) {
        memcpy(g->buffer + off, data, n);
    } else {
        memcpy(g->buffer + off, data, RING_BYTES - off);
        memcpy(g->buffer, data + (RING_BYTES - off), n - (RING_BYTES - off));
    }
    g->cur += n;
    atomic_store_explicit(g->tail, g->cur, memory_order_release);
    g->submit_ticks += now_tsc() - t0;
    g->commands++;
    g->bytes += n;
}

static void guest_wait_all(struct guest *g, bool record)
{
    const uint32_t tail = g->cur;
    const uint64_t t0 = now_tsc();
    while ((int32_t)(atomic_load_explicit(g->head, memory_order_acquire) - tail) < 0) __builtin_ia32_pause();
    if (record && g->syncs < 1u << 20) g->sync_ticks[g->syncs++] = now_tsc() - t0;
}

static unsigned rnd_next(uint32_t *s)
{
    *s ^= *s << 13;
    *s ^= *s >> 17;
    *s ^= *s << 5;
    return *s;
}

static void *guest_thread(void *arg)
{
    struct guest *g = arg;
    pin(g->cpu);
    uint8_t scratch[4096];
    uint64_t next_id = 1000000;
    uint32_t rng = 0x2545f491u;
    const uint64_t end = now_tsc() + (uint64_t)(g->seconds * 1e9 / ns_per_tsc);
    unsigned until_sync = g->sync_every;
    for (;;) {
        for (unsigned p = 0; p < POOLS; p++) {
            if (now_tsc() >= end) goto done;
            uint64_t ids[SETS_PER_POOL];
            size_t n = enc_reset(scratch, 513, 1000 + p);
            spin_ns(g->work_ns);
            guest_submit(g, scratch, n);
            for (unsigned s = 0; s < SETS_PER_POOL; s++) {
                ids[s] = next_id++;
                n = enc_alloc(scratch, 513, 1000 + p, 900, ids[s]);
                spin_ns(g->work_ns);
                guest_submit(g, scratch, n);
            }
            for (unsigned u = 0; u < UPD_PER_POOL; u++) {
                const unsigned kind = g->wide ? 3 : u % 5 == 4 ? 2 : (u % 5 == 3 ? 1 : 0);
                const unsigned res = g->resn > 8 ? (unsigned)(rnd_next(&rng) % (g->resn - 4)) : (u % 2 ? 0 : 4);
                if (g->cold) {
                    flush_id(g->sets, ids[u % SETS_PER_POOL]);
                    for (unsigned i = 0; i < 4; i++) {
                        flush_id(g->table, ENC_BUFFER + res + i);
                        flush_id(g->table, ENC_SAMPLER + res + i);
                        flush_id(g->table, ENC_VIEW + res + i);
                    }
                    _mm_mfence();
                }
                n = enc_update(scratch, 513, ids[u % SETS_PER_POOL], kind, res);
                spin_ns(g->work_ns);
                guest_submit(g, scratch, n);
                if (g->sync_every && !--until_sync) {
                    guest_wait_all(g, true);
                    until_sync = g->sync_every;
                }
            }
        }
    }
done:
    guest_wait_all(g, false);
    return NULL;
}

/* ---- a recorded frame ----
 * Shadow of the Tomb Raider's heavy scene (console log of pf286, 20,079-20,094 s, 578 frames; the ring's sampled_ops, one command in 256): of 14,330 commands a frame 190 reset a
 * descriptor pool, 5,378 allocate one set and 8,455 write one, 5.5 MB in all, which is seven writes an update.  The ring spent 14.0 ms on these; the other 300 commands
 * (queue submits, streams for the workers, small command buffers), 1.8 ms, are the driver's and the workers' business and not in here.
 * The fake driver below does what RADV does with these three commands, on objects of its size spread over more memory than the caches hold. */
enum { FRAME_POOLS = 190, FRAME_SETS = 5378, FRAME_UPDATES = 8455, FRAMES_IN_FLIGHT = 3, FRAME_KINDS = 6, FRAME_RES = 19990, SET_BYTES = 768 };
struct native_set { struct native_set *next; char base[56]; struct native_layout *layout; char mid[24]; uint8_t *ptr; char rest[56]; };
struct native_layout { atomic_uint refs; char pad[60]; uint32_t offset[16]; };
struct native_pool { struct native_set *live, *recycled; uint8_t *memory; size_t used; };
static struct native_layout native_layout;
static struct native_pool native_pools[FRAMES_IN_FLIGHT * FRAME_POOLS];
static uint8_t *native_buffers, *native_samplers, *native_views;
enum { BUFFER_STRIDE = 256, SAMPLER_STRIDE = 256, VIEW_STRIDE = 1024 };

static VKAPI_ATTR VkResult VKAPI_CALL frame_alloc(VkDevice dev, const VkDescriptorSetAllocateInfo *info, VkDescriptorSet *sets)
{
    struct native_pool *pool = (struct native_pool *)(uintptr_t)info->descriptorPool;
    struct native_layout *layout = (struct native_layout *)(uintptr_t)info->pSetLayouts[0];
    struct native_set *set = pool->recycled;
    pool->recycled = set->next;
    memset(set, 0, sizeof(*set));
    set->layout = layout;
    set->ptr = pool->memory + pool->used;
    pool->used += SET_BYTES;
    set->next = pool->live;
    pool->live = set;
    atomic_fetch_add(&layout->refs, 1);
    sets[0] = (VkDescriptorSet)(uintptr_t)set;
    return VK_SUCCESS;
}
static VKAPI_ATTR VkResult VKAPI_CALL frame_reset(VkDevice dev, VkDescriptorPool handle, VkDescriptorPoolResetFlags flags)
{
    struct native_pool *pool = (struct native_pool *)(uintptr_t)handle;
    spin_ns(spin_reset);
    for (struct native_set *set = pool->live, *next; set; set = next) {
        next = set->next;
        atomic_fetch_sub(&set->layout->refs, 1);
        set->next = pool->recycled;
        pool->recycled = set;
    }
    pool->live = NULL;
    pool->used = 0;
    return VK_SUCCESS;
}
static VKAPI_ATTR void VKAPI_CALL frame_update(VkDevice dev, uint32_t writes, const VkWriteDescriptorSet *w, uint32_t copies, const VkCopyDescriptorSet *c)
{
    for (; writes--; w++) {
        const struct native_set *set = (const struct native_set *)(uintptr_t)w->dstSet;
        uint8_t *to = set->ptr + set->layout->offset[w->dstBinding & 15];
        if (w->descriptorType == VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER) {
            const uint8_t *buffer = (const uint8_t *)(uintptr_t)w->pBufferInfo->buffer;
            uint64_t size, address;
            memcpy(&size, buffer + 72, 8);
            memcpy(&address, buffer + 88, 8);
            address += w->pBufferInfo->offset;
            const uint32_t range = w->pBufferInfo->range == VK_WHOLE_SIZE ? size - w->pBufferInfo->offset : w->pBufferInfo->range;
            const uint32_t words[4] = { address, address >> 32 & 0xffff, range, 0x31016fac };
            memcpy(to, words, sizeof(words));
        } else {
            memcpy(to, (const uint8_t *)(uintptr_t)w->pImageInfo->imageView + 188, 64);
            memcpy(to + 64, (const uint8_t *)(uintptr_t)w->pImageInfo->sampler + 120, 16);
        }
    }
}

/* The bytes of one frame, and where each command ends. */
struct frame { uint8_t *data; uint32_t *end; unsigned commands; };
static struct frame frame_commands(unsigned index, uint64_t *next_id, uint32_t *rng)
{
    struct frame f = { .data = malloc(8u << 20), .end = malloc((FRAME_POOLS + FRAME_SETS + FRAME_UPDATES) * sizeof(uint32_t)) };
    assert(f.data && f.end);
    size_t at = 0;
    unsigned sets = 0, updates = 0;
    for (unsigned p = 0; p < FRAME_POOLS; p++) {
        const unsigned pool = 1000 + (index % FRAMES_IN_FLIGHT) * FRAME_POOLS + p;
        at += enc_reset(f.data + at, 513, pool);
        f.end[f.commands++] = at;
        for (const unsigned to = FRAME_SETS * (p + 1) / FRAME_POOLS; sets < to;) {
            const uint64_t id = (*next_id)++;
            at += enc_alloc(f.data + at, 513, pool, 900, id);
            f.end[f.commands++] = at;
            for (sets++; updates < (uint64_t)FRAME_UPDATES * sets / FRAME_SETS; updates++) {
                at += enc_update(f.data + at, 513, id, 3, rnd_next(rng) % (FRAME_RES - 4));
                f.end[f.commands++] = at;
            }
        }
    }
    return f;
}

struct frames { struct guest *g; struct frame frame[FRAME_KINDS * FRAMES_IN_FLIGHT]; unsigned count; double *ms; };
static void *frame_thread(void *arg)
{
    struct frames *f = arg;
    struct guest *g = f->g;
    pin(g->cpu);
    for (unsigned n = 0; n < f->count; n++) {
        const struct frame *frame = &f->frame[n % (FRAME_KINDS * FRAMES_IN_FLIGHT)];
        const uint64_t t0 = now_tsc();
        for (unsigned c = 0; c < frame->commands; c++) {
            const uint32_t from = c ? frame->end[c - 1] : 0;
            spin_ns(g->work_ns);
            guest_submit(g, frame->data + from, frame->end[c] - from);
        }
        guest_wait_all(g, false);
        f->ms[n] = (now_tsc() - t0) * ns_per_tsc / 1e6;
    }
    return NULL;
}
static int cmp_double(const void *a, const void *b) { const double x = *(const double *)a, y = *(const double *)b; return (x > y) - (x < y); }

static void frame_objects(struct vkr_device *dev, struct vkr_object *layout, struct vkr_object *res, unsigned stride, struct vkr_descriptor_pool *pools)
{
    dev->proc_table.AllocateDescriptorSets = frame_alloc;
    dev->proc_table.ResetDescriptorPool = frame_reset;
    dev->proc_table.UpdateDescriptorSets = frame_update;
    for (unsigned i = 0; i < 16; i++) native_layout.offset[i] = i * 96;
    layout->handle.u64 = (uintptr_t)&native_layout;
    native_buffers = aligned_alloc(64, (size_t)stride * BUFFER_STRIDE);
    native_samplers = aligned_alloc(64, (size_t)stride * SAMPLER_STRIDE);
    native_views = aligned_alloc(64, (size_t)stride * VIEW_STRIDE);
    assert(native_buffers && native_samplers && native_views);
    memset(native_buffers, 1, (size_t)stride * BUFFER_STRIDE);
    memset(native_samplers, 2, (size_t)stride * SAMPLER_STRIDE);
    memset(native_views, 3, (size_t)stride * VIEW_STRIDE);
    for (unsigned i = 0; i < stride; i++) {
        res[i].handle.u64 = (uintptr_t)(native_buffers + (size_t)i * BUFFER_STRIDE);
        res[stride + i].handle.u64 = (uintptr_t)(native_samplers + (size_t)i * SAMPLER_STRIDE);
        res[2 * stride + i].handle.u64 = (uintptr_t)(native_views + (size_t)i * VIEW_STRIDE);
    }
    enum { EACH = FRAME_SETS / FRAME_POOLS + 2 };
    struct native_set *sets = aligned_alloc(64, (size_t)FRAMES_IN_FLIGHT * FRAME_POOLS * EACH * sizeof(*sets));
    uint8_t *memory = aligned_alloc(4096, (size_t)FRAMES_IN_FLIGHT * FRAME_POOLS * EACH * SET_BYTES);
    assert(sets && memory);
    memset(memory, 0, (size_t)FRAMES_IN_FLIGHT * FRAME_POOLS * EACH * SET_BYTES);
    const unsigned total = FRAMES_IN_FLIGHT * FRAME_POOLS * EACH;
    for (unsigned i = 0; i < total; i++) { /* a pool's sets lie apart, as the driver's heap hands them out */
        struct native_pool *pool = &native_pools[i % (FRAMES_IN_FLIGHT * FRAME_POOLS)];
        struct native_set *set = &sets[(uint64_t)i * 7919 % total];
        set->next = pool->recycled;
        pool->recycled = set;
    }
    for (unsigned i = 0; i < FRAMES_IN_FLIGHT * FRAME_POOLS; i++) {
        native_pools[i].memory = memory + (size_t)i * EACH * SET_BYTES;
        pools[i].base.handle.u64 = (uintptr_t)&native_pools[i];
    }
}

static int cmp_u64(const void *a, const void *b)
{
    const uint64_t x = *(const uint64_t *)a, y = *(const uint64_t *)b;
    return (x > y) - (x < y);
}

int main(int argc, char **argv)
{
    const double seconds = argc > 1 ? atof(argv[1]) : 3;
    const unsigned work_ns = argc > 2 ? atoi(argv[2]) : 0;
    const int consumer_cpu = argc > 3 ? atoi(argv[3]) : -1, producer_cpu = argc > 4 ? atoi(argv[4]) : -1;
    const unsigned sync_every = argc > 5 ? atoi(argv[5]) : 1000;
    calibrate();
    if (getenv("NATIVE")) { spin_reset = 1800; spin_alloc = 70; spin_update = 60; }
    if (getenv("RESET_NS")) spin_reset = atoi(getenv("RESET_NS"));
    if (getenv("ALLOC_NS")) spin_alloc = atoi(getenv("ALLOC_NS"));
    if (getenv("UPDATE_NS")) spin_update = atoi(getenv("UPDATE_NS"));
    setenv("PS5WL_VENUS_PROFILE", "0 0 0 0 3", 0); /* no timing, no PC sampler, the stream workers as shipped */
    venus_profile_start();

    struct vkr_context *c = calloc(1, sizeof(*c));
    assert(c);
    c->ctx_id = 45;
    c->stream_workers = venus_stream_workers(c->ctx_id); /* what vkr_context_create does: the shipped profile's workers (3) */
    assert(mtx_init(&c->object_mutex, mtx_plain) == thrd_success);
    assert(mtx_init(&c->resource_mutex, mtx_plain) == thrd_success);
    assert(mtx_init(&c->lane_guard, mtx_plain) == thrd_success);
    assert(mtx_init(&c->wait_ring.mutex, mtx_plain) == thrd_success);
    assert(cnd_init(&c->wait_ring.cond) == thrd_success);
    list_inithead(&c->rings);
    assert(vkr_object_table_init(&c->object_table));
    assert(vkr_object_table_init(&c->set_table));
    c->resource_table = _mesa_hash_table_create(NULL, _mesa_hash_u32, _mesa_key_u32_equal);
    assert(c->resource_table);
    assert(vkr_cs_decoder_init(&c->decoder, c) == thrd_success);
    c->dispatch.data = c;
    c->dispatch.decoder = (struct vn_cs_decoder *)&c->decoder;
    vkr_context_init_descriptor_pool_dispatch(c);
    vkr_context_init_descriptor_set_dispatch(c);

    struct vkr_device dev = { .base = { .id = 513, .type = VK_OBJECT_TYPE_DEVICE, .handle.device = (VkDevice)(uintptr_t)13 },
        .proc_table = { .AllocateDescriptorSets = fake_alloc, .ResetDescriptorPool = fake_reset, .UpdateDescriptorSets = fake_update } };
    assert(mtx_init(&dev.object_mutex, mtx_plain) == thrd_success);
    list_inithead(&dev.objects);
    vkr_context_add_object(c, &dev.base);
    const unsigned frames = getenv("FRAME") ? (unsigned)atoi(getenv("FRAME")) : 0;
    struct vkr_object layout = { .id = 900, .type = VK_OBJECT_TYPE_DESCRIPTOR_SET_LAYOUT, .handle.u64 = 211 };
    const unsigned RES = frames ? FRAME_RES : getenv("RESN") ? (unsigned)atoi(getenv("RESN")) + 4 : 64;
    struct vkr_object *res = calloc(RES * 3, sizeof(*res));
    for (unsigned i = 0; i < RES; i++) {
        res[i] = (struct vkr_object){ .id = ENC_BUFFER + i, .type = VK_OBJECT_TYPE_BUFFER, .handle.u64 = 3000 + i };
        res[RES + i] = (struct vkr_object){ .id = ENC_SAMPLER + i, .type = VK_OBJECT_TYPE_SAMPLER, .handle.u64 = 4000 + i };
        res[2 * RES + i] = (struct vkr_object){ .id = ENC_VIEW + i, .type = VK_OBJECT_TYPE_IMAGE_VIEW, .handle.u64 = 5000 + i };
    }
    /* PIN=n: n long-lived objects (views) made at IDs spread over the directory, the way a game that creates views while it runs pins the blocks the descriptor set IDs come round to
     * (the console's ring slept on the object table's overflow lock: pf248 `outer=` of op 79 and 77). */
    const unsigned npin = getenv("PIN") ? (unsigned)atoi(getenv("PIN")) : 0;
    struct vkr_object *pins = calloc(npin ? npin : 1, sizeof(*pins));
    for (unsigned i = 0; i < npin; i++) {
        const uint64_t idx = ((uint64_t)i * 2654435761u) % VKR_OT_DIR_SIZE;
        pins[i] = (struct vkr_object){ .id = ((idx + 40 * VKR_OT_DIR_SIZE) << VKR_OT_LEAF_BITS) | 33, .type = VK_OBJECT_TYPE_IMAGE_VIEW, .handle.u64 = 90000 + i };
        vkr_context_add_object(c, &pins[i]);
    }
    struct vkr_descriptor_pool *pools = calloc(ALL_POOLS, sizeof(*pools));
    for (unsigned i = 0; i < ALL_POOLS; i++)
        pools[i].base = (struct vkr_object){ .id = 1000 + i, .type = VK_OBJECT_TYPE_DESCRIPTOR_POOL, .handle.u64 = 2000 + i };
    if (frames) frame_objects(&dev, &layout, res, RES, pools);
    vkr_context_add_object(c, &layout);
    for (unsigned i = 0; i < RES * 3; i++) vkr_context_add_object(c, &res[i]);
    for (unsigned i = 0; i < ALL_POOLS; i++) vkr_context_add_object(c, &pools[i].base);

    const size_t total = BUFFER_OFF + RING_BYTES + EXTRA_BYTES + REPLY_BYTES;
    uint8_t *mem = aligned_alloc(4096, (total + 4095) & ~4095ul);
    assert(mem);
    memset(mem, 0, total);
    struct vkr_resource memory = { .res_id = 1, .fd_type = VIRGL_RESOURCE_FD_SHM, .u.data = mem, .size = total };
    assert(_mesa_hash_table_insert(c->resource_table, &memory.res_id, &memory));
    struct vkr_ring_layout rl = {
        .resource = &memory, .head = { HEAD_OFF, HEAD_OFF + 4 }, .tail = { TAIL_OFF, TAIL_OFF + 4 }, .status = { STATUS_OFF, STATUS_OFF + 4 },
        .buffer = { BUFFER_OFF, BUFFER_OFF + RING_BYTES }, .extra = { BUFFER_OFF + RING_BYTES, BUFFER_OFF + RING_BYTES + EXTRA_BYTES },
    };
    struct vkr_ring *ring = vkr_ring_create(&rl, c, UINT64_C(1) << 40);
    assert(ring);
    ring->id = 7;
    list_add(&ring->head, &c->rings);
    vkr_cs_encoder_set_stream(&ring->encoder, &memory, BUFFER_OFF + RING_BYTES + EXTRA_BYTES, REPLY_BYTES);

    pin(consumer_cpu); /* the ring thread inherits this */
    vkr_ring_start(ring);
    assert(ring->started);
    struct guest g = { .head = (atomic_uint *)(mem + HEAD_OFF), .tail = (atomic_uint *)(mem + TAIL_OFF), .buffer = mem + BUFFER_OFF,
                       .work_ns = work_ns, .sync_every = sync_every, .cpu = producer_cpu, .seconds = seconds,
                       .resn = getenv("RESN") ? (unsigned)atoi(getenv("RESN")) : 0, .cold = getenv("COLD") != NULL, .wide = getenv("WIDE") != NULL, .table = &c->object_table, .sets = &c->set_table };
    g.sync_ticks = calloc(1u << 20, sizeof(uint64_t));
    pthread_t t;
    if (frames) {
        struct frames f = { .g = &g, .count = frames, .ms = calloc(frames, sizeof(double)) };
        uint64_t next_id = 1000000;
        uint32_t rng = 0x2545f491u;
        for (unsigned i = 0; i < FRAME_KINDS * FRAMES_IN_FLIGHT; i++) f.frame[i] = frame_commands(i, &next_id, &rng);
        assert(!pthread_create(&t, NULL, frame_thread, &f));
        pthread_join(t, NULL);
        assert(vkr_ring_stop(ring) && !atomic_load(&c->cs_fatal_error));
        qsort(f.ms, frames, sizeof(double), cmp_double);
        printf("FRAME commands=%u kib=%u work_ns=%u frames=%u ms_min=%.2f ms_median=%.2f ms_p90=%.2f stalls=%llu\n", f.frame[0].commands,
               f.frame[0].end[f.frame[0].commands - 1] / 1024, work_ns, frames, f.ms[0], f.ms[frames / 2], f.ms[frames * 9 / 10], (unsigned long long)g.stalls);
        return 0;
    }
    struct timespec w0, w1;
    clock_gettime(CLOCK_MONOTONIC, &w0);
    assert(!pthread_create(&t, NULL, guest_thread, &g));
    pthread_join(t, NULL);
    clock_gettime(CLOCK_MONOTONIC, &w1);
    clockid_t cid;
    struct timespec cpu = {0};
    if (!pthread_getcpuclockid(ring->thread, &cid)) clock_gettime(cid, &cpu);
    const double wall = (w1.tv_sec - w0.tv_sec) + (w1.tv_nsec - w0.tv_nsec) * 1e-9, ring_cpu = cpu.tv_sec + cpu.tv_nsec * 1e-9;
    assert(vkr_ring_stop(ring));

    qsort(g.sync_ticks, g.syncs, sizeof(uint64_t), cmp_u64);
    const double tick_us = ns_per_tsc / 1000.;
    const double p50 = g.syncs ? g.sync_ticks[g.syncs / 2] * tick_us : 0, p99 = g.syncs ? g.sync_ticks[g.syncs * 99 / 100] * tick_us : 0,
                 pmax = g.syncs ? g.sync_ticks[g.syncs - 1] * tick_us : 0;
    printf("RESULT lazy=%d inplace=%d work_ns=%u cmds=%llu cmds_per_s=%.0f MB_per_s=%.1f ring_cpu_ns_per_cmd=%.0f ring_cpu_pct=%.1f guest_submit_ns=%.0f "
           "stalls=%llu stall_ms=%.3f stall_max_us=%.1f sync_n=%u sync_p50_us=%.2f sync_p99_us=%.2f sync_max_us=%.2f\n",
           !(venus_ring_opts & VENUS_RING_NO_LAZY_HEAD), !!(venus_ring_opts & VENUS_RING_INPLACE), work_ns, (unsigned long long)g.commands,
           g.commands / wall, g.bytes / wall / 1e6, ring_cpu * 1e9 / g.commands, ring_cpu / wall * 100, g.submit_ticks * ns_per_tsc / g.commands,
           (unsigned long long)g.stalls, g.stall_ticks * ns_per_tsc / 1e6, g.stall_max_ticks * tick_us, g.syncs, p50, p99, pmax);
    return 0;
}
