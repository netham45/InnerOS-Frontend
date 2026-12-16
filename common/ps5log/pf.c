#include "pf.h"

#if defined(PS5WL_PF) && PS5WL_PF
#include "ps5log.h"

#include <dlfcn.h>
#include <errno.h>
#include <inttypes.h>
#include <pthread.h>
#ifdef __FreeBSD__
#include <pthread_np.h>
#endif
#include <stdatomic.h>
#include <sched.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#define NS_PER_MS UINT64_C(1000000)
#define NS_PER_S UINT64_C(1000000000)
/* Each producer has a bounded 12 KiB MPSC queue, regardless of workload. */
#define PF_RING_SIZE 256u
#define PF_LAST_KIND 0x14ffu
#define PF_THR_CPU 0x14f0u
#define PF_AGG_BUCKETS 256u
#define PF_CLOSE_GRACE_MS 100u
_Static_assert(ATOMIC_LONG_LOCK_FREE == 2 && ATOMIC_LLONG_LOCK_FREE == 2 &&
               ATOMIC_INT_LOCK_FREE == 2, "PF needs lock-free counters");

struct pf_record {
    uint64_t t0, t1;
    uint32_t kind, tid;
    uint64_t a, b, c;
};
_Static_assert(sizeof(struct pf_record) == 48, "PF record layout changed");
struct pf_slot {
    struct pf_record record;
    _Atomic uint64_t published;
};
enum pf_layer { PF_GPUD, PF_COMP, PF_LAYERS };
struct pf_stream {
    _Atomic uint64_t head, tail;
    struct pf_slot ring[PF_RING_SIZE];
    _Atomic uint32_t drop[PF_LAST_KIND + 1];
    uint32_t sent;
};
static struct pf_stream streams[PF_LAYERS];
static const char *const layers[PF_LAYERS] = { "gpud", "comp" };
enum { PF_SOURCE_GPUD = 1u, PF_SOURCE_RADV = 2u,
       PF_SOURCE_HCPU = 4u, PF_SOURCE_COMP = 8u };
static _Atomic unsigned sources;
static _Atomic unsigned enabled;
static pthread_mutex_t init_lock = PTHREAD_MUTEX_INITIALIZER;
static int worker_started;
static _Atomic uint64_t scale_q32, mono_offset;
static _Atomic uint64_t window_begin_ns, window_width_ns;
struct pf_clock_pair { uint64_t mono_ns, tsc; };

/* Unset means the pf release default: every subsystem is enabled. An empty
 * list disables all subsystems. Exact comma-delimited tokens avoid prefixes. */
int ps5pf_enabled(const char *name)
{
    const char *list = getenv("INNEROS_PF");
    if (!list)
        return 1;
    const size_t n = strlen(name);
    for (const char *p = list; *p;) {
        const char *end = strchr(p, ',');
        if (!end)
            end = p + strlen(p);
        if ((size_t)(end - p) == n && !memcmp(p, name, n))
            return 1;
        p = *end ? end + 1 : end;
    }
    return 0;
}

static uint64_t mono_now(void)
{
    struct timespec ts;
    return clock_gettime(CLOCK_MONOTONIC, &ts) == 0 ?
        (uint64_t)ts.tv_sec * NS_PER_S + (uint64_t)ts.tv_nsec : 0;
}
static uint64_t tick(void)
{
    __asm__ volatile("lfence" ::: "memory");
    return ps5pf_tsc();
}
static uint64_t scaled_tick(uint64_t tsc, uint64_t scale)
{
    return (uint64_t)(((__uint128_t)tsc * scale) >> 32);
}
uint64_t ps5pf_ns_from_tsc(uint64_t tsc)
{
    const uint64_t scale = atomic_load_explicit(&scale_q32, memory_order_acquire);
    return scale ? atomic_load_explicit(&mono_offset, memory_order_relaxed) +
        scaled_tick(tsc, scale) : 0;
}
uint64_t ps5pf_now_ns(void)
{
    return ps5pf_ns_from_tsc(tick());
}
int ps5pf_sample_contains(uint64_t ns)
{
    const uint64_t begin = atomic_load_explicit(&window_begin_ns, memory_order_acquire);
    return begin && ns - begin < atomic_load_explicit(&window_width_ns, memory_order_relaxed);
}

static void append(struct pf_stream *stream, uint32_t kind, uint32_t tid,
                   uint64_t t0, uint64_t t1, uint64_t a, uint64_t b, uint64_t c);
struct pf_thread_role { const char *name; uint32_t id; unsigned layer; };
static const struct pf_thread_role thread_roles[] = {
    { "comp-main", 1, PF_COMP }, { "videoout", 2, PF_COMP },
    { "render-wait", 3, PF_COMP }, { "flip", 4, PF_COMP },
    { "vtest-client", 5, PF_GPUD }, { "vtest-worker", 6, PF_GPUD },
    { "context-worker", 7, PF_GPUD }, { "ring-worker", 8, PF_GPUD },
    { "fence-watcher", 9, PF_GPUD }, { "radv-kick", 10, PF_GPUD },
    { "ring-monitor", 11, PF_GPUD }, { "queue-sync", 12, PF_GPUD },
    { "gpud-accept", 13, PF_GPUD }, { "gpud-watchdog", 14, PF_GPUD },
    { "gpud-scanout", 15, PF_GPUD }, { "gpud-proof", 16, PF_GPUD },
    { "gpud-render-server", 18, PF_GPUD },
    { "pf-printer", 19, PF_COMP }, { "comp-input", 21, PF_COMP },
    { "comp-watchdog", 22, PF_COMP },
};
void ps5pf_thread_cpu_tick(const char *role)
{
    static _Thread_local struct {
        uint64_t last_tsc, last_ns, last_cpu, window;
        uint32_t tid, role_id;
        unsigned layer;
        int resolved;
    } state;
    const uint64_t tsc = ps5pf_tsc();
    if (!ps5pf_on_tsc(tsc))
        return;
    const uint64_t window = tsc / PS5PF_PERIOD_TSC;
    if (state.window == window && tsc - state.last_tsc < PF_TSC_KHZ)
        return;
    if (!state.resolved) {
        state.resolved = 1;
#ifdef __FreeBSD__
        state.tid = (uint32_t)pthread_getthreadid_np();
#else
        /* Host test fallback: synthetic pthread identity, not a BSD TID. */
        state.tid = (uint32_t)(uintptr_t)pthread_self();
#endif
        for (unsigned i = 0; i < sizeof(thread_roles) / sizeof(thread_roles[0]); ++i)
            if (!strcmp(role, thread_roles[i].name)) {
                state.role_id = thread_roles[i].id;
                state.layer = thread_roles[i].layer;
                break;
            }
        if (!state.role_id)
            return;
    }
    if (!(atomic_load_explicit(&enabled, memory_order_relaxed) & (1u << state.layer)) ||
        !(atomic_load_explicit(&sources, memory_order_relaxed) & PF_SOURCE_HCPU))
        return;
    struct timespec ts;
    if (clock_gettime(CLOCK_THREAD_CPUTIME_ID, &ts))
        return;
    const uint64_t cpu = (uint64_t)ts.tv_sec * NS_PER_S + (uint64_t)ts.tv_nsec;
    const uint64_t now = ps5pf_ns_from_tsc(tsc);
    if (state.window == window && cpu >= state.last_cpu && now >= state.last_ns)
        append(&streams[state.layer], PF_THR_CPU, state.tid, state.last_ns, now,
               state.role_id, cpu - state.last_cpu, cpu);
    state.window = window;
    state.last_tsc = tsc;
    state.last_ns = now;
    state.last_cpu = cpu;
}

static struct pf_clock_pair clock_pair(void)
{
    struct pf_clock_pair best = { 0, 0 };
    uint64_t width = UINT64_MAX;
    /* Reject preemption and slow clock reads by choosing the tightest bracket. */
    for (unsigned i = 0; i < 8; ++i) {
        const uint64_t lo = tick();
        const uint64_t ns = mono_now();
        const uint64_t hi = tick();
        if (ns && hi - lo < width) {
            width = hi - lo;
            best = (struct pf_clock_pair){ ns, lo + width / 2 };
        }
    }
    return best;
}

static void sleep_ns(uint64_t ns)
{
    struct timespec duration = { .tv_sec = (time_t)(ns / NS_PER_S),
                                 .tv_nsec = (long)(ns % NS_PER_S) };
    while (nanosleep(&duration, &duration) < 0 && errno == EINTR) {}
}

struct pf_aggregate { _Atomic uint64_t key, count, first, wait, hold; };
static struct pf_aggregate lock_sums[PF_AGG_BUCKETS], cmd_sums[PF_AGG_BUCKETS],
                           nested_sums[PF_AGG_BUCKETS], gpud_lock_sums[PF_AGG_BUCKETS];
static _Atomic unsigned active_writers;
static _Atomic uint64_t hb_agc, hb_kick, hb_seq;       /* window-boundary heartbeat counters (see hb_emit) */
static void (*_Atomic hb_poll)(void);
extern void *ps5wl_vulkan_symbol(const char *name) __attribute__((weak));

static int aggregate(struct pf_aggregate *table, uint64_t key, uint64_t t0,
                     uint64_t wait, uint64_t hold)
{
    const unsigned slot = (unsigned)((key * UINT64_C(11400714819323198485)) >> 56);
    for (unsigned n = 0; n < PF_AGG_BUCKETS; ++n) {
        struct pf_aggregate *entry = &table[(slot + n) & (PF_AGG_BUCKETS - 1)];
        uint64_t found = atomic_load_explicit(&entry->key, memory_order_relaxed);
        if (!found && atomic_compare_exchange_strong_explicit(
                &entry->key, &found, key + 1, memory_order_relaxed, memory_order_relaxed))
            found = key + 1;
        if (found != key + 1)
            continue;
        uint64_t first = atomic_load_explicit(&entry->first, memory_order_relaxed);
        for (unsigned tries = 0; !first || t0 < first; ++tries) {
            if (tries == 4)
                return 0;
            if (atomic_compare_exchange_weak_explicit(&entry->first, &first, t0,
                                                       memory_order_relaxed, memory_order_relaxed))
                break;
        }
        atomic_fetch_add_explicit(&entry->count, 1, memory_order_relaxed);
        atomic_fetch_add_explicit(&entry->wait, wait, memory_order_relaxed);
        atomic_fetch_add_explicit(&entry->hold, hold, memory_order_relaxed);
        return 1;
    }
    return 0;
}
static void drop_record(struct pf_stream *stream, uint32_t kind)
{
    if (kind <= PF_LAST_KIND)
        atomic_fetch_add_explicit(&stream->drop[kind], 1, memory_order_relaxed);
}
static void append(struct pf_stream *stream, uint32_t kind, uint32_t tid,
                   uint64_t t0, uint64_t t1, uint64_t a, uint64_t b, uint64_t c)
{
    if (!t0)
        return;
    /* Close seals this SC gate before checking the SC writer count: a
     * preempted producer cannot read a stale open window after that check. */
    atomic_fetch_add_explicit(&active_writers, 1, memory_order_seq_cst);
    const uint64_t begin = atomic_load_explicit(&window_begin_ns, memory_order_seq_cst);
    const uint64_t width = atomic_load_explicit(&window_width_ns, memory_order_relaxed);
    /* HCPU sample sets are one-per-second, bounded and never window-scoped;
     * the printer drains them between windows (see worker). */
    if (!(kind >= 0x1400 && kind < PF_THR_CPU) &&
        (!begin || (t0 - begin >= width && t1 - begin >= width)))
        goto done;
    if (kind == 0x120d)
        atomic_fetch_add_explicit(&hb_agc, 1, memory_order_relaxed);
    else if (kind == 0x120e)
        atomic_fetch_add_explicit(&hb_kick, 1, memory_order_relaxed);
    if (stream == &streams[PF_GPUD] &&
        (kind == 0x1115 || kind == 0x111a || kind == 0x1107 || kind == 0x1005)) {
        const uint64_t duration = t1 >= t0 ? t1 - t0 : 0;
        if (kind == 0x1115) {
            const uint64_t wait = c < duration ? c : duration;
            if (aggregate(lock_sums, (a << 32) | (uint32_t)b, t0, wait,
                          duration - wait) && wait < 200000)
                goto done;
        } else if (kind == 0x1005) {
            /* c is the absolute acquire time; contended or long-held locks stay
             * individual rows, the rest fold into GPUD_LOCK_SUMMARY per class. */
            const uint64_t acquired = c < t0 ? t0 : c > t0 + duration ? t0 + duration : c;
            const uint64_t wait = acquired - t0;
            if (aggregate(gpud_lock_sums, b, t0, wait, duration - wait) &&
                wait < 200000 && duration - wait < 1000000)
                goto done;
        } else if (duration < 100000 &&
                   aggregate(kind == 0x1107 ? nested_sums : cmd_sums,
                             (uint32_t)c, t0, 0, duration))
            goto done;
        if (kind == 0x111a)
            kind = 0x1106;
    }
    const struct pf_record row = { t0, t1 < t0 ? t0 : t1, kind, tid, a, b, c };
    uint64_t head = atomic_load_explicit(&stream->head, memory_order_relaxed);
    for (;;) {
        const uint64_t tail = atomic_load_explicit(&stream->tail, memory_order_acquire);
        if (head - tail >= PF_RING_SIZE) {
            drop_record(stream, kind);
            goto done;
        }
        if (atomic_compare_exchange_weak_explicit(&stream->head, &head, head + 1,
                                                   memory_order_relaxed, memory_order_relaxed))
            break;
    }
    struct pf_slot *slot = &stream->ring[head % PF_RING_SIZE];
    slot->record = row;
    atomic_store_explicit(&slot->published, head + 1, memory_order_release);
done:
    atomic_fetch_sub_explicit(&active_writers, 1, memory_order_release);
}
void ps5pf_rec(uint32_t kind, uint32_t tid, uint64_t t0, uint64_t t1,
               uint64_t a, uint64_t b, uint64_t c)
{
    const unsigned layer = kind >= 0x1300 && kind < 0x1500 ? PF_COMP : PF_GPUD;
    const unsigned source = kind >= 0x1200 && kind < 0x1300 ? PF_SOURCE_RADV :
        kind >= 0x1400 && kind < 0x1500 ? PF_SOURCE_HCPU :
        layer == PF_COMP ? PF_SOURCE_COMP : PF_SOURCE_GPUD;
    if (!(atomic_load_explicit(&enabled, memory_order_relaxed) & (1u << layer)) ||
        !(atomic_load_explicit(&sources, memory_order_relaxed) & source))
        return;
    append(&streams[layer], kind, tid, t0, t1, a, b, c);
}
void ps5pf_rec_comp(uint32_t kind, uint32_t tid, uint64_t t0, uint64_t t1,
                    uint64_t a, uint64_t b, uint64_t c)
{
    const unsigned source = kind >= 0x1400 && kind < 0x1500 ?
        PF_SOURCE_HCPU : PF_SOURCE_COMP;
    if ((atomic_load_explicit(&enabled, memory_order_relaxed) & (1u << PF_COMP)) &&
        (atomic_load_explicit(&sources, memory_order_relaxed) & source))
        append(&streams[PF_COMP], kind, tid, t0, t1, a, b, c);
}
/* Frontend rows travel as packed "pfb" lines (the core's wire format): seven
 * ULEB128 words per record (absolute t, duration, kind, tid, a, b, c) in base64,
 * decoded by pf_analyze.py. The shared TCP log ring holds 256 lines, so one
 * record per line capped a whole window at ~250 rows; a line now carries tens.
 * Only the printer thread touches the pack, so it needs no atomics. */
#define PF_PACK_ROWS 40u
#define PF_PACK_RAW 600u
#define PF_PACK_ROW_MAX 70u
#define PF_PACK_AGE_NS (4 * NS_PER_MS)
struct pf_pack {
    uint8_t raw[PF_PACK_RAW];
    uint32_t kind[PF_PACK_ROWS];
    unsigned n, bytes;
    uint64_t w, first_ns;
};
static struct pf_pack packs[PF_LAYERS];

static unsigned put_varint(uint8_t *out, uint64_t v)
{
    unsigned n = 0;
    while (v >= 0x80) {
        out[n++] = (uint8_t)(v | 0x80);
        v >>= 7;
    }
    out[n++] = (uint8_t)v;
    return n;
}
static unsigned base64(char *out, const uint8_t *in, unsigned n)
{
    static const char digits[] =
        "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    unsigned o = 0;
    for (unsigned i = 0; i < n; i += 3) {
        const uint32_t v = (uint32_t)in[i] << 16 | (i + 1 < n ? (uint32_t)in[i + 1] << 8 : 0) |
                           (i + 2 < n ? in[i + 2] : 0);
        out[o++] = digits[v >> 18];
        out[o++] = digits[(v >> 12) & 63];
        out[o++] = i + 1 < n ? digits[(v >> 6) & 63] : '=';
        out[o++] = i + 2 < n ? digits[v & 63] : '=';
    }
    out[o] = '\0';
    return o;
}
static void pack_flush(unsigned layer)
{
    struct pf_pack *pack = &packs[layer];
    struct pf_stream *stream = &streams[layer];
    char text[(PF_PACK_RAW + 2) / 3 * 4 + 1];
    if (!pack->n)
        return;
    base64(text, pack->raw, pack->bytes);
    if (ps5log_pf("pfb %s w=%" PRIu64 " n=%u abs %s", layers[layer], pack->w, pack->n, text))
        stream->sent += pack->n;
    else
        for (unsigned i = 0; i < pack->n; ++i)
            drop_record(stream, pack->kind[i]);
    pack->n = pack->bytes = 0;
}
static void pack_row(unsigned layer, uint64_t w, const struct pf_record *r)
{
    struct pf_pack *pack = &packs[layer];
    if (pack->n && (pack->w != w || pack->n == PF_PACK_ROWS ||
                    pack->bytes + PF_PACK_ROW_MAX > PF_PACK_RAW))
        pack_flush(layer);
    uint8_t *out = pack->raw + pack->bytes;
    const uint64_t words[7] = { r->t0, r->t1 - r->t0, r->kind, r->tid, r->a, r->b, r->c };
    for (unsigned i = 0; i < 7; ++i)
        out += put_varint(out, words[i]);
    pack->bytes = (unsigned)(out - pack->raw);
    if (!pack->n) {
        pack->w = w;
        pack->first_ns = mono_now();
    }
    pack->kind[pack->n++] = r->kind;
}
/* Packs are shipped when full, when they have waited PF_PACK_AGE_NS, or when
 * `final` closes the window; the window header's record count follows `sent`. */
static void drain(unsigned layer, uint64_t w, int final)
{
    struct pf_stream *stream = &streams[layer];
    uint64_t tail = atomic_load_explicit(&stream->tail, memory_order_relaxed);
    while (tail != atomic_load_explicit(&stream->head, memory_order_acquire)) {
        struct pf_slot *slot = &stream->ring[tail % PF_RING_SIZE];
        if (atomic_load_explicit(&slot->published, memory_order_acquire) != tail + 1)
            break;
        const struct pf_record row = slot->record;
        pack_row(layer, w, &row);
        atomic_store_explicit(&stream->tail, ++tail, memory_order_release);
    }
    if (packs[layer].n && (final || mono_now() - packs[layer].first_ns >= PF_PACK_AGE_NS))
        pack_flush(layer);
}
static void drain_aggregates(uint64_t w)
{
    struct pf_aggregate *tables[] = { lock_sums, cmd_sums, nested_sums, gpud_lock_sums };
    static const uint32_t summary_kinds[] = { 0x1118, 0x1119, 0x111b, 0x1026 };
    for (unsigned which = 0; which < 4; ++which)
        for (unsigned i = 0; i < PF_AGG_BUCKETS; ++i) {
            struct pf_aggregate *entry = &tables[which][i];
            const uint64_t key = atomic_exchange_explicit(&entry->key, 0, memory_order_relaxed);
            if (!key)
                continue;
            const uint64_t count = atomic_exchange_explicit(&entry->count, 0, memory_order_relaxed);
            const uint64_t first = atomic_exchange_explicit(&entry->first, 0, memory_order_relaxed);
            const uint64_t wait = atomic_exchange_explicit(&entry->wait, 0, memory_order_relaxed);
            const uint64_t hold = atomic_exchange_explicit(&entry->hold, 0, memory_order_relaxed);
            if (!count)
                continue;
            const int locks = which == 0 || which == 3;
            const struct pf_record row = {
                first, first, summary_kinds[which], locks ? (uint32_t)count : 0, key - 1,
                locks ? wait : count, hold,
            };
            pack_row(PF_GPUD, w, &row);
        }
    pack_flush(PF_GPUD);
}
static void print_window(unsigned layer, uint64_t w, uint64_t t0, uint64_t t1,
                         uint64_t tsc0, uint64_t skipped, struct pf_clock_pair clock)
{
    struct pf_stream *stream = &streams[layer];
    uint64_t dropped = 0;
    for (unsigned i = 0; i <= PF_LAST_KIND; ++i)
        dropped += atomic_load_explicit(&stream->drop[i], memory_order_relaxed);
    ps5log("pf %s win w=%" PRIu64 " t0=%" PRIu64 " t1=%" PRIu64
           " tsc0=%" PRIu64 " tsc1=%" PRIu64 " base=%" PRIu64
           " recs=%u dropped=%" PRIu64 " skipped=%" PRIu64 " stream=1 drop=-",
           layers[layer], w, t0, t1, tsc0, tsc0 + PS5PF_WINDOW_TSC,
           t0, stream->sent, dropped, skipped);
    ps5log("pf %s clock w=%" PRIu64 " mono_ns=%" PRIu64 " tsc=%" PRIu64,
           layers[layer], w, clock.mono_ns, clock.tsc);
    for (unsigned i = 0; i <= PF_LAST_KIND; ++i) {
        const uint32_t count = atomic_exchange_explicit(&stream->drop[i], 0, memory_order_relaxed);
        if (count)
            ps5log("pf %s drop w=%" PRIu64 " drop=%u:%u", layers[layer], w, i, count);
    }
    stream->sent = 0;
}
/* ---- window-boundary heartbeat (diagnostic) ---------------------------------------------------------------------
 * Deaths of PRT/BL4 sessions cluster in the first milliseconds of a pf window.  From 100 ms before a window to 150 ms after it this worker writes
 * a `pf fe hb` line (every ms from 2 ms before to 30 ms after the open, else every 10 ms) with the gpud/comp producer progress, so the order in which
 * the layers stop is visible in the main stream:
 *   g=<head>/<tail> c=<head>/<tail>  records appended / drained per layer ring (a producer that stopped stops advancing head)
 *   ag/kk   RADV_AGC / RADV_KICK records seen in windows: submissions handed to the kernel and kicks that returned (ag - kk = work in the kernel)
 *   aw      producers inside append() right now
 * and polls the core's PF ring through the hook the compositor installs (ps5pf_set_hb_poll), which otherwise reaches the stream only every 50 ms. */
#define PF_HB_PRE_MS 100u
#define PF_HB_FAST_BEFORE_MS 2u
#define PF_HB_FAST_AFTER_MS 30u
#define PF_HB_SLOW_MS 10u
#define PF_HB_POLL_END_MS 150u

static void
hb_poll_core(void)
{
    void (*poll)(void) = atomic_load_explicit(&hb_poll, memory_order_acquire);
    if (poll)
        poll();
}

static void
hb_emit(uint64_t w, uint64_t tsc0)
{
    const uint64_t now = tick();
    const uint64_t scale = atomic_load_explicit(&scale_q32, memory_order_acquire);
    const int64_t off_us = now >= tsc0 ? (int64_t)(scaled_tick(now - tsc0, scale) / 1000) :
                                         -(int64_t)(scaled_tick(tsc0 - now, scale) / 1000);
    ps5log("pf fe hb w=%" PRIu64 " o=%" PRId64 " k=%" PRIu64 " src=%x g=%" PRIu64 "/%" PRIu64 " c=%" PRIu64 "/%" PRIu64
           " ag=%" PRIu64 " kk=%" PRIu64 " aw=%u tsc=%" PRIu64,
           w, off_us, atomic_fetch_add_explicit(&hb_seq, 1, memory_order_relaxed),
           atomic_load_explicit(&sources, memory_order_relaxed) | atomic_load_explicit(&enabled, memory_order_relaxed) << 4,
           atomic_load_explicit(&streams[PF_GPUD].head, memory_order_relaxed),
           atomic_load_explicit(&streams[PF_GPUD].tail, memory_order_relaxed),
           atomic_load_explicit(&streams[PF_COMP].head, memory_order_relaxed),
           atomic_load_explicit(&streams[PF_COMP].tail, memory_order_relaxed),
           atomic_load_explicit(&hb_agc, memory_order_relaxed), atomic_load_explicit(&hb_kick, memory_order_relaxed),
           (unsigned)atomic_load_explicit(&active_writers, memory_order_relaxed), now);
}

void ps5pf_set_hb_poll(void (*poll)(void))
{
    atomic_store_explicit(&hb_poll, poll, memory_order_release);
}

void ps5pf_fe_counters(struct ps5pf_fe_counters *out)
{
    out->gpud_head = atomic_load_explicit(&streams[PF_GPUD].head, memory_order_relaxed);
    out->gpud_tail = atomic_load_explicit(&streams[PF_GPUD].tail, memory_order_relaxed);
    out->comp_head = atomic_load_explicit(&streams[PF_COMP].head, memory_order_relaxed);
    out->comp_tail = atomic_load_explicit(&streams[PF_COMP].tail, memory_order_relaxed);
    out->agc = atomic_load_explicit(&hb_agc, memory_order_relaxed);
    out->kick = atomic_load_explicit(&hb_kick, memory_order_relaxed);
    out->windows = tick() / PS5PF_PERIOD_TSC;
    out->writers = (unsigned)atomic_load_explicit(&active_writers, memory_order_relaxed);
    out->sources_enabled = atomic_load_explicit(&sources, memory_order_relaxed) | atomic_load_explicit(&enabled, memory_order_relaxed) << 4;
}

static void *worker(void *unused)
{
    (void)unused;
    const struct pf_clock_pair start = clock_pair();
    sleep_ns(100 * NS_PER_MS);
    struct pf_clock_pair clock = clock_pair();
    if (!start.mono_ns || clock.mono_ns <= start.mono_ns || clock.tsc <= start.tsc) {
        ps5log("pf: could not calibrate host monotonic clock");
        return NULL;
    }
    const uint64_t scale = (uint64_t)((double)(clock.mono_ns - start.mono_ns) *
                                     4294967296.0 / (double)(clock.tsc - start.tsc));
    atomic_store_explicit(&mono_offset, clock.mono_ns - scaled_tick(clock.tsc, scale),
                          memory_order_relaxed);
    const uint64_t width = scaled_tick(PS5PF_WINDOW_TSC, scale);
    atomic_store_explicit(&window_width_ns, width, memory_order_relaxed);
    atomic_store_explicit(&scale_q32, scale, memory_order_release);
    void (*radv_drain)(void) = NULL;
    uint64_t previous = 0;
    for (;;) {
        const uint64_t w = tick() / PS5PF_PERIOD_TSC + 1;
        const uint64_t tsc0 = w * PS5PF_PERIOD_TSC;
        while (tick() < tsc0) {
            const uint64_t remaining = scaled_tick(tsc0 - tick(), scale);
            const int hcpu = (atomic_load_explicit(&enabled, memory_order_relaxed) &
                              (1u << PF_COMP)) &&
                (atomic_load_explicit(&sources, memory_order_relaxed) & PF_SOURCE_HCPU);
            /* HCPU sets arrive between windows; they print as part of the
             * next window so its header's record count stays exact. */
            if (hcpu)
                drain(PF_COMP, w, 1);
            uint64_t slice = hcpu ? 20 * NS_PER_MS : 100 * NS_PER_MS;
            if (remaining <= PF_HB_PRE_MS * NS_PER_MS) {
                hb_emit(w, tsc0);
                hb_poll_core();
                slice = remaining > (PF_HB_SLOW_MS + PF_HB_FAST_BEFORE_MS) * NS_PER_MS ? PF_HB_SLOW_MS * NS_PER_MS :
                        remaining > PF_HB_FAST_BEFORE_MS * NS_PER_MS ? remaining - PF_HB_FAST_BEFORE_MS * NS_PER_MS : NS_PER_MS;
            }
            sleep_ns(remaining < slice ? remaining : slice);
        }
        const uint64_t t0 = ps5pf_ns_from_tsc(tsc0);
        const unsigned mask = atomic_load_explicit(&enabled, memory_order_acquire);
        const uint64_t skipped = previous ? w - previous - 1 : 0;
        previous = w;
        if (tick() >= tsc0 + PS5PF_WINDOW_TSC)
            continue;
        atomic_store_explicit(&window_begin_ns, t0, memory_order_seq_cst);
        ps5pf_thread_cpu_tick("pf-printer");
        uint64_t hb_next_ms = PF_HB_FAST_AFTER_MS;
        while (tick() < tsc0 + PS5PF_WINDOW_TSC + PF_CLOSE_GRACE_MS * PF_TSC_KHZ) {
            ps5pf_thread_cpu_tick("pf-printer");
            for (unsigned layer = 0; layer < PF_LAYERS; ++layer)
                if (mask & (1u << layer))
                    drain(layer, w, 0);
            const uint64_t hb_ms = (tick() - tsc0) / PF_TSC_KHZ;
            if (hb_ms < PF_HB_POLL_END_MS) {
                if (hb_ms < PF_HB_FAST_AFTER_MS || hb_ms >= hb_next_ms) {
                    hb_emit(w, tsc0);
                    if (hb_ms >= PF_HB_FAST_AFTER_MS)
                        hb_next_ms = hb_ms + PF_HB_SLOW_MS;
                }
                hb_poll_core();
            }
            sleep_ns(NS_PER_MS);
        }
        ps5pf_thread_cpu_tick("pf-printer");
        if (ps5pf_enabled("radv")) {
            if (!radv_drain && ps5wl_vulkan_symbol)
                radv_drain = (void (*)(void))ps5wl_vulkan_symbol("ps5wl_radv_pf_drain");
            if (!radv_drain)
                radv_drain = (void (*)(void))dlsym(RTLD_DEFAULT, "ps5wl_radv_pf_drain");
            if (radv_drain)
                radv_drain();
        }
        atomic_store_explicit(&window_begin_ns, 0, memory_order_seq_cst);
        while (atomic_load_explicit(&active_writers, memory_order_seq_cst)) {
            for (unsigned layer = 0; layer < PF_LAYERS; ++layer)
                if (mask & (1u << layer))
                    drain(layer, w, 0);
            sleep_ns(NS_PER_MS);
        }
        for (unsigned layer = 0; layer < PF_LAYERS; ++layer)
            if (mask & (1u << layer))
                drain(layer, w, 1);
        if (mask & (1u << PF_GPUD))
            drain_aggregates(w);
        clock = (struct pf_clock_pair){ mono_now(), tick() };
        for (unsigned layer = 0; layer < PF_LAYERS; ++layer)
            if (mask & (1u << layer))
                print_window(layer, w, t0, t0 + width, tsc0, skipped, clock);
        if (clock.mono_ns)
            atomic_store_explicit(&mono_offset, clock.mono_ns -
                                  scaled_tick(clock.tsc, scale), memory_order_relaxed);
    }
}
void ps5pf_init(const char *layer)
{
    const unsigned bit = !strcmp(layer, "gpud") ? 1u << PF_GPUD :
                         !strcmp(layer, "comp") ? 1u << PF_COMP : 0;
    if (!bit || (bit == (1u << PF_COMP) ?
                 !ps5pf_enabled("comp") && !ps5pf_enabled("hcpu") :
                 !ps5pf_enabled("gpud") && !ps5pf_enabled("radv")))
        return;
    unsigned mask = 0;
    if (ps5pf_enabled("gpud")) mask |= PF_SOURCE_GPUD;
    if (ps5pf_enabled("radv")) mask |= PF_SOURCE_RADV;
    if (ps5pf_enabled("hcpu")) mask |= PF_SOURCE_HCPU;
    if (ps5pf_enabled("comp")) mask |= PF_SOURCE_COMP;
    atomic_store_explicit(&sources, mask, memory_order_relaxed);
    pthread_mutex_lock(&init_lock);
    if (atomic_load_explicit(&enabled, memory_order_acquire) & bit) {
        pthread_mutex_unlock(&init_lock);
        return;
    }
    atomic_fetch_or_explicit(&enabled, bit, memory_order_release);
    if (!worker_started) {
        pthread_attr_t attr;
        int rc = pthread_attr_init(&attr);
        if (!rc) {
            rc = pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
            if (!rc) {
                pthread_t thread;
                rc = pthread_create(&thread, &attr, worker, NULL);
            }
            pthread_attr_destroy(&attr);
        }
        if (rc) {
            atomic_fetch_and_explicit(&enabled, ~bit, memory_order_release);
            ps5log("pf %s init failed rc=%d", layer, rc);
        } else {
            worker_started = 1;
        }
    }
    pthread_mutex_unlock(&init_lock);
}
#endif
