/* vkr 0167, lazy ring-head publication, on a real ring thread (with and without stream workers) fed by a guest-like producer:
 *  - safety: the head the guest can read never passes a command that has not finished (the fake driver call reads the head while it runs);
 *  - the head reaches the tail once the ring idles (within a few milliseconds), and after the ring stops;
 *  - a command with a reply shows its head at once, while a long command later in the same batch is still running;
 *  - the guest never stalls for good: a producer much faster than a slow consumer fills the ring (128 KiB and 16 KiB) and finishes, so the head keeps coming at a stride;
 *  - a ring that sleeps is woken as the driver wakes it: at most one notification an idle timeout, also when that one came while the ring was awake (vkr 0241);
 *  - the point of it: a watcher counts the head values the guest could have seen; lazy publication shows a fraction of the switched-off count.
 * Every scenario runs with the switch off too (venus_ring_opts) and must pass the safety and progress checks there as well; only the count differs. */
#define _GNU_SOURCE
#include <assert.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <x86intrin.h>

#include "venus_metrics.h"
#include "vkr_context.h"
#include "vkr_descriptor_set.h"
#include "vkr_device.h"
#include "vkr_ring.h"

enum { CTRL = 192, EXTRA = 64, REPLY = 4096, RESET_BYTES = 28 };

static double ns_per_tsc;
static void calibrate(void)
{
    struct timespec a, b;
    clock_gettime(CLOCK_MONOTONIC, &a);
    const uint64_t t0 = __rdtsc();
    do { clock_gettime(CLOCK_MONOTONIC, &b); } while ((b.tv_sec - a.tv_sec) * 1000000000LL + (b.tv_nsec - a.tv_nsec) < 100000000LL);
    ns_per_tsc = ((b.tv_sec - a.tv_sec) * 1e9 + (b.tv_nsec - a.tv_nsec)) / (double)(__rdtsc() - t0);
}
static void spin_ns(double ns)
{
    const uint64_t t0 = __rdtsc(), n = (uint64_t)(ns / ns_per_tsc);
    while (__rdtsc() - t0 < n) __builtin_ia32_pause();
}
static double now_ms(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return t.tv_sec * 1e3 + t.tv_nsec * 1e-6;
}

/* the fake driver: ResetDescriptorPool is the bounded command (the head is not published before it) */
static atomic_uint resets, violations;
static atomic_uint *watch_head;
static uint32_t first_start;      /* ring position of the first reset of the scenario */
static unsigned reset_spin_ns, long_reset_at, long_reset_ms;
/* the driver hands the ring its next command while it runs one: every batch is one command and the ring never idles, however busy the machine is */
struct rig;
static struct rig *feed;
static unsigned feed_left, heads_seen;
static uint32_t last_head;
static void put_reset(struct rig *r);
static VKAPI_ATTR VkResult VKAPI_CALL fake_reset(VkDevice dev, VkDescriptorPool pool, VkDescriptorPoolResetFlags flags)
{
    const unsigned i = atomic_fetch_add(&resets, 1);
    /* the head the guest reads is never past the start of the command being run: the commands are RESET_BYTES apiece from first_start (the reply command of the
     * reply scenario is not counted here, it has its own check) */
    const uint32_t head = atomic_load_explicit(watch_head, memory_order_acquire);
    if ((int32_t)(head - (first_start + i * RESET_BYTES)) > 0)
        atomic_fetch_add(&violations, 1);
    if (feed) {
        heads_seen += head != last_head;
        last_head = head;
        if (feed_left) { feed_left--; put_reset(feed); }
    }
    if (reset_spin_ns) spin_ns(reset_spin_ns);
    if (long_reset_ms && i == long_reset_at) {
        const struct timespec nap = { .tv_nsec = long_reset_ms * 1000000L };
        nanosleep(&nap, NULL);
    }
    return VK_SUCCESS;
}
static void version_handler(UNUSED struct vn_dispatch_context *d, struct vn_command_vkEnumerateInstanceVersion *args)
{
    *args->pApiVersion = 7;
    args->ret = VK_SUCCESS;
}

struct rig {
    struct vkr_context *c;
    struct vkr_ring *ring;
    uint8_t *mem;
    uint32_t ring_bytes, cur;
    struct vkr_device dev;
    struct vkr_descriptor_pool pool;
};

static uint64_t idle_timeout_ns = UINT64_C(1) << 40; /* never */
static struct rig *rig_start(uint32_t ring_bytes, unsigned streams, unsigned opts)
{
    char profile[32];
    snprintf(profile, sizeof(profile), "0 0 0 0 %u", streams);
    setenv("PS5WL_VENUS_PROFILE", profile, 1);
    venus_profile_start();
    venus_ring_opts = opts;
    struct rig *r = calloc(1, sizeof(*r));
    struct vkr_context *c = r->c = calloc(1, sizeof(*c));
    assert(r && c);
    c->ctx_id = 45;
    c->stream_workers = venus_stream_workers(c->ctx_id); /* what vkr_context_create does: the profile's workers (0 when its fifth value is 0) */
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
    c->dispatch.dispatch_vkEnumerateInstanceVersion = version_handler;
    r->dev = (struct vkr_device){ .base = { .id = 513, .type = VK_OBJECT_TYPE_DEVICE, .handle.device = (VkDevice)(uintptr_t)13 },
                                  .proc_table = { .ResetDescriptorPool = fake_reset } };
    assert(mtx_init(&r->dev.object_mutex, mtx_plain) == thrd_success);
    list_inithead(&r->dev.objects);
    vkr_context_add_object(c, &r->dev.base);
    r->pool.base = (struct vkr_object){ .id = 100, .type = VK_OBJECT_TYPE_DESCRIPTOR_POOL, .handle.u64 = 2000 };
    vkr_context_add_object(c, &r->pool.base);

    r->ring_bytes = ring_bytes;
    const size_t total = CTRL + ring_bytes + EXTRA + REPLY;
    r->mem = aligned_alloc(4096, (total + 4095) & ~4095ul);
    assert(r->mem);
    memset(r->mem, 0, total);
    struct vkr_resource *memory = calloc(1, sizeof(*memory));
    *memory = (struct vkr_resource){ .res_id = 1, .fd_type = VIRGL_RESOURCE_FD_SHM, .u.data = r->mem, .size = total };
    assert(_mesa_hash_table_insert(c->resource_table, &memory->res_id, memory));
    struct vkr_ring_layout rl = {
        .resource = memory, .head = { 0, 4 }, .tail = { 64, 68 }, .status = { 128, 132 },
        .buffer = { CTRL, CTRL + ring_bytes }, .extra = { CTRL + ring_bytes, CTRL + ring_bytes + EXTRA },
    };
    r->ring = vkr_ring_create(&rl, c, idle_timeout_ns);
    assert(r->ring);
    r->ring->id = 7;
    list_add(&r->ring->head, &c->rings);
    vkr_cs_encoder_set_stream(&r->ring->encoder, memory, CTRL + ring_bytes + EXTRA, REPLY);
    watch_head = (atomic_uint *)(r->mem + 0);
    atomic_store(&resets, 0);
    atomic_store(&violations, 0);
    first_start = 0;
    reset_spin_ns = long_reset_at = long_reset_ms = 0;
    vkr_ring_start(r->ring);
    assert(r->ring->started);
    return r;
}

static void rig_stop(struct rig *r, bool head_is_tail)
{
    assert(vkr_ring_stop(r->ring));
    if (head_is_tail) /* stopped: the head has reached the tail */
        assert(atomic_load((atomic_uint *)(r->mem + 0)) == atomic_load((atomic_uint *)(r->mem + 64)));
    vkr_cs_encoder_fini(&r->ring->encoder);
    vkr_ring_destroy(r->ring);
}

/* vn_ring_submit */
static void put(struct rig *r, const void *data, size_t n)
{
    atomic_uint *head = (atomic_uint *)(r->mem + 0), *tail = (atomic_uint *)(r->mem + 64);
    for (double t0 = now_ms(); r->cur + n - atomic_load_explicit(head, memory_order_acquire) > r->ring_bytes;) {
        __builtin_ia32_pause();
        assert(now_ms() - t0 < 20000 && "the guest never got ring space: the head stopped coming");
    }
    const size_t off = r->cur & (r->ring_bytes - 1), first = off + n <= r->ring_bytes ? n : r->ring_bytes - off;
    memcpy(r->mem + CTRL + off, data, first);
    memcpy(r->mem + CTRL, (const uint8_t *)data + first, n - first);
    r->cur += n;
    atomic_store_explicit(tail, r->cur, memory_order_release);
}

static void put_reset(struct rig *r)
{
    static const uint8_t wire[RESET_BYTES] = { 0x4c, 0, 0, 0, 0, 0, 0, 0, 0x01, 0x02, 0, 0, 0, 0, 0, 0, 100, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0 };
    put(r, wire, sizeof(wire));
}

static void wait_head(struct rig *r, uint32_t target, double ms, const char *what)
{
    const double t0 = now_ms();
    while ((int32_t)(atomic_load_explicit((atomic_uint *)(r->mem + 0), memory_order_acquire) - target) < 0) {
        if (now_ms() - t0 > ms) {
            fprintf(stderr, "%s: head %u did not reach %u in %.0f ms\n", what, atomic_load((atomic_uint *)(r->mem + 0)), target, ms);
            exit(1);
        }
        __builtin_ia32_pause();
    }
}

/* 1. a paced guest (about 1.5 us a command: batches of one or two): safety and idle publication */
static void paced(unsigned streams, unsigned opts, unsigned commands)
{
    struct rig *r = rig_start(128 * 1024, streams, opts);
    for (unsigned i = 0; i < commands; i++) {
        spin_ns(1500);
        put_reset(r);
    }
    const double t0 = now_ms();
    wait_head(r, r->cur, 50, "paced: idle publication");
    const double idle_ms = now_ms() - t0;
    assert(atomic_load(&resets) == commands && !atomic_load(&violations));
    printf("  paced   streams=%u lazy=%d: %u commands, head reached the tail %.2f ms after the last command\n", streams, !(opts & VENUS_RING_NO_LAZY_HEAD), commands,
           idle_ms);
    rig_stop(r, true);
}

/* how many head values the guest is shown over batches of one command each */
static unsigned heads_shown(unsigned streams, unsigned opts, unsigned commands)
{
    struct rig *r = rig_start(128 * 1024, streams, opts);
    feed_left = commands - 1;
    heads_seen = last_head = 0;
    feed = r;
    put_reset(r);
    wait_head(r, commands * RESET_BYTES, 20000, "one command a batch");
    assert(atomic_load(&resets) == commands && !atomic_load(&violations));
    feed = NULL;
    rig_stop(r, true);
    return heads_seen;
}

/* 2. a reply shows its head at once: a long command after it in the same batch does not hold it back */
static void reply_is_immediate(unsigned streams, unsigned opts)
{
    struct rig *r = rig_start(128 * 1024, streams, opts);
    long_reset_at = 0;
    long_reset_ms = 300;
    /* batch = [EnumerateInstanceVersion with a reply, ResetDescriptorPool (sleeps 300 ms in the driver)]: written before the tail moves */
    uint8_t wire[16 + RESET_BYTES];
    const uint32_t version[4] = { VK_COMMAND_TYPE_vkEnumerateInstanceVersion_EXT, VK_COMMAND_GENERATE_REPLY_BIT_EXT, 1, 0 };
    memcpy(wire, version, 16);
    const uint8_t reset[RESET_BYTES] = { 0x4c, 0, 0, 0, 0, 0, 0, 0, 0x01, 0x02, 0, 0, 0, 0, 0, 0, 100, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0 };
    memcpy(wire + 16, reset, RESET_BYTES);
    first_start = 16;
    put(r, wire, sizeof(wire));
    const double t0 = now_ms();
    wait_head(r, 16, 100, "reply: the head after a command with a reply");
    const double reply_ms = now_ms() - t0;
    assert(reply_ms < 100);
    wait_head(r, r->cur, 2000, "reply: the batch");
    assert(!atomic_load(&violations));
    printf("  reply   streams=%u lazy=%d: head %.2f ms after the batch was written, the 300 ms command after the reply still running\n", streams,
           !(opts & VENUS_RING_NO_LAZY_HEAD), reply_ms);
    rig_stop(r, true);
}

/* 3. a guest much faster than the ring fills it and still finishes: the head comes at a stride */
static void flood(unsigned streams, unsigned opts, uint32_t ring_bytes, unsigned commands)
{
    struct rig *r = rig_start(ring_bytes, streams, opts);
    reset_spin_ns = 3000; /* the ring is the slow side */
    const double t0 = now_ms();
    for (unsigned i = 0; i < commands; i++)
        put_reset(r);
    wait_head(r, r->cur, 60000, "flood");
    assert(atomic_load(&resets) == commands && !atomic_load(&violations));
    printf("  flood   streams=%u lazy=%d ring=%u: %u commands through a ring that holds %u, %.0f ms\n", streams, !(opts & VENUS_RING_NO_LAZY_HEAD), ring_bytes,
           commands, ring_bytes / RESET_BYTES, now_ms() - t0);
    rig_stop(r, true);
}

/* 4. the ring is stopped while its last command runs: the head of what it finished is shown on the way out (no idle pass comes) */
static void stop_in_command(unsigned streams, unsigned opts)
{
    struct rig *r = rig_start(128 * 1024, streams, opts);
    long_reset_at = 2;
    long_reset_ms = 200;
    for (unsigned i = 0; i < 3; i++) {
        put_reset(r);
        spin_ns(20000);
    }
    for (double t0 = now_ms(); atomic_load(&resets) < 3;)
        assert(now_ms() - t0 < 2000);
    printf("  stop    streams=%u lazy=%d: stopping the ring inside its third command\n", streams, !(opts & VENUS_RING_NO_LAZY_HEAD));
    /* Without workers the command that was running finishes and counts: head == tail.  With workers a ring that is stopping leaves the rest of its batch (the command
     * that ended after the stop was asked for is not recorded, as before 0167), so the head is the two commands before it. */
    rig_stop(r, !streams);
    {
        const uint32_t head = atomic_load((atomic_uint *)(r->mem + 0));
        assert(head >= 2 * RESET_BYTES && head % RESET_BYTES == 0 && head <= r->cur);
    }
    assert(!atomic_load(&violations));
}

/* 5. a program sends a command just as its ring goes to sleep.  The ring finds the command by itself, and the driver, which saw the ring idle, has read its clock and notifies the
 * ring a little later: `late` of an idle timeout after the command.  The driver sends no other notification for one idle timeout (vn_ring_submit_internal).  The program's next
 * command comes within it, `next` after the notification: it must run.  (Shadow of the Tomb Raider's first loading screen stayed for good, 2026-12-27.) */
static void late_notification(unsigned streams, double late, double next)
{
    const double timeout_ms = 100;
    idle_timeout_ns = (uint64_t)(timeout_ms * 1e6);
    struct rig *r = rig_start(16 * 1024, streams, 0);
    atomic_uint *const status = (atomic_uint *)(r->mem + 128);
    put_reset(r);
    wait_head(r, r->cur, 2000, "late notification: the first command");
    spin_ns(late * timeout_ms * 1e6);
    double notified = now_ms();
    vkr_ring_notify(r->ring);
    spin_ns(next * timeout_ms * 1e6);
    put_reset(r);
    if ((atomic_load(status) & VK_RING_STATUS_IDLE_BIT_MESA) && now_ms() - notified >= timeout_ms)
        vkr_ring_notify(r->ring);
    wait_head(r, r->cur, 2000, "late notification: the command after it");
    /* nothing more: the ring sleeps, and one notification wakes it */
    for (const double t0 = now_ms(); !(atomic_load(status) & VK_RING_STATUS_IDLE_BIT_MESA);)
        assert(now_ms() - t0 < 20 * timeout_ms && "the ring never slept");
    put_reset(r);
    vkr_ring_notify(r->ring);
    wait_head(r, r->cur, 2000, "late notification: a sleeping ring");
    assert(atomic_load(&resets) == 3 && !atomic_load(&violations));
    printf("  notify  streams=%u: %.0f %% of an idle timeout late, the next command %.0f %% after it\n", streams, late * 100, next * 100);
    rig_stop(r, true);
    idle_timeout_ns = UINT64_C(1) << 40;
}

int main(void)
{
    calibrate();
    for (unsigned streams = 0; streams <= 3; streams += 3) {
        paced(streams, VENUS_RING_NO_LAZY_HEAD, 20000);
        paced(streams, 0, 20000);
        const unsigned off = heads_shown(streams, VENUS_RING_NO_LAZY_HEAD, 20000), on = heads_shown(streams, 0, 20000);
        printf("  head values shown with lazy publication: %u, without: %u\n", on, off);
        assert(on * 4 < off); /* the point of it */
        reply_is_immediate(streams, 0);
        reply_is_immediate(streams, VENUS_RING_NO_LAZY_HEAD);
        late_notification(streams, .2, .9);
        late_notification(streams, .8, .5);
        stop_in_command(streams, 0);
        stop_in_command(streams, VENUS_RING_NO_LAZY_HEAD);
        flood(streams, 0, 128 * 1024, 30000);
        flood(streams, 0, 16 * 1024, 5000);
        flood(streams, VENUS_RING_NO_LAZY_HEAD, 16 * 1024, 5000);
        /* decoding in place (0168; off by default): batches that wrap the ring are copied, the rest are not; every command must still decode (the fake driver counts them) */
        paced(streams, VENUS_RING_INPLACE, 20000);
        flood(streams, VENUS_RING_INPLACE, 128 * 1024, 30000);
        flood(streams, VENUS_RING_INPLACE, 16 * 1024, 5000);
        flood(streams, VENUS_RING_INPLACE | VENUS_RING_NO_LAZY_HEAD, 16 * 1024, 5000);
        reply_is_immediate(streams, VENUS_RING_INPLACE);
    }
    printf("ok\n");
    return 0;
}
