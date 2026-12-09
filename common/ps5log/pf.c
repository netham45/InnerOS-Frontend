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

#ifndef PF_MAX_LINES
#define PF_MAX_LINES 4000
#endif
#ifndef PF_CLOSE_GRACE_MS
#define PF_CLOSE_GRACE_MS 100
#endif
#define NS_PER_MS UINT64_C(1000000)
#define NS_PER_S UINT64_C(1000000000)
#define PF_IDLE_TSC (PS5PF_PERIOD_TSC - PS5PF_WINDOW_TSC)
#define PF_LIMIT_IDLE(tsc) ((tsc) < PF_IDLE_TSC / 4 ? (tsc) : PF_IDLE_TSC / 4)
#define PF_CLOSE_GRACE_TSC PF_LIMIT_IDLE(UINT64_C(1) * (PF_TSC_KHZ) * (PF_CLOSE_GRACE_MS))
#define PF_RECORDS 196608u /* 9 MiB per enabled layer; pf7 projection < 160k. */
#define PF_GPU_RESERVED 8192u /* RADV GPU timing/calibration cannot be crowded out. */
#define PF_CPU_RESERVED 8192u /* Up to 64 threads sampled every ms per PF window. */
#define PF_NORMAL_RECORDS (PF_RECORDS - PF_GPU_RESERVED - PF_CPU_RESERVED)
#define PF_AGG_BUCKETS 4096u
#define PF_SUMMARY_RESERVED (3u * PF_AGG_BUCKETS)
#define PF_EVENT_RECORDS (PF_NORMAL_RECORDS - PF_SUMMARY_RESERVED)
/* 25 lines per 20 ms permits 4800 lines per four-second window per layer. */
#if PF_MAX_LINES != 4800
#undef PF_MAX_LINES
#define PF_MAX_LINES 4800
#endif
#define PF_LAST_KIND 0x14ffu
#define PF_THR_CPU 0x14f0u
#define PF_PACKED_BYTES 690u /* Up to 920 base64 characters plus the envelope. */
#define PF_BARE_LINE 960u
#define PF_PRINT_BATCH 25u
#define PF_PRINT_PAUSE_NS (20 * NS_PER_MS)
#define PF_PRINT_GUARD_TSC PF_LIMIT_IDLE(UINT64_C(1) * (PF_TSC_KHZ))

_Static_assert(PF_TSC_KHZ > 0 && PF_PERIOD_MS > PF_WINDOW_MS && PF_WINDOW_MS > 0 &&
               PF_CLOSE_GRACE_MS >= 0, "PF needs both an active and an inactive interval");
_Static_assert(4 * ((PF_PACKED_BYTES + 2) / 3) +
               sizeof("pfb gpud w=18446744073709551615 n=690 ") - 1 <= PF_BARE_LINE,
               "PF packed line exceeds the logger envelope");
_Static_assert(ATOMIC_LONG_LOCK_FREE == 2 && ATOMIC_LLONG_LOCK_FREE == 2 &&
               ATOMIC_INT_LOCK_FREE == 2, "PF needs lock-free counters");

struct pf_record {
    uint64_t t0, t1;
    uint32_t kind, tid;
    uint64_t a, b, c;
};
_Static_assert(sizeof(struct pf_record) == 48, "PF record layout changed");

struct pf_stream {
    /* High 32 bits: window token (zero when closed). Low 32 bits: next
     * index, including overflow attempts. Closing invalidates even a
     * writer preempted before its reservation CAS. */
    _Atomic uint64_t cursor, priority_cursor, cpu_cursor;
    _Atomic unsigned completed, priority_completed, cpu_completed;
    _Atomic uint32_t drop[PF_LAST_KIND + 1];
    struct pf_record *records;
};
struct pf_aggregate {
    _Atomic uint64_t key; /* packed key plus one, zero means free */
    _Atomic uint64_t count, first, wait, hold;
};
static struct pf_aggregate lock_sums[PF_AGG_BUCKETS], cmd_sums[PF_AGG_BUCKETS],
                           nested_sums[PF_AGG_BUCKETS];
static _Atomic unsigned aggregate_pending;

static int aggregate(struct pf_aggregate *table, uint64_t key, uint64_t t0,
                     uint64_t wait, uint64_t hold)
{
    /* Only a few contexts and opcodes are hot. Bound probing and fall back to
     * the original record if a pathological capture fills the table. */
    uint32_t slot = (uint32_t)((key * UINT64_C(11400714819323198485)) >> 52);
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
                return 0; /* Keep the individual record rather than spin. */
            if (atomic_compare_exchange_weak_explicit(
                    &entry->first, &first, t0, memory_order_relaxed, memory_order_relaxed))
                break;
        }
        atomic_fetch_add_explicit(&entry->count, 1, memory_order_relaxed);
        atomic_fetch_add_explicit(&entry->wait, wait, memory_order_relaxed);
        atomic_fetch_add_explicit(&entry->hold, hold, memory_order_relaxed);
        return 1;
    }
    return 0;
}
enum pf_layer { PF_GPUD, PF_COMP, PF_LAYERS };
static struct pf_stream streams[PF_LAYERS];
static struct pf_record *scratch;
static const char *const layers[PF_LAYERS] = { "gpud", "comp" };
static _Atomic unsigned enabled;
static pthread_mutex_t init_lock = PTHREAD_MUTEX_INITIALIZER;
static int worker_started;

/* Host CPU batches are optional in the standalone gpud executable. */
extern void ps5wl_native_cpu_pf_drain(uint64_t w, ps5pf_rec_fn sink) __attribute__((weak));
/* Diagnostic binaries can link the recorder without the gpud Vulkan loader. */
extern void *ps5wl_vulkan_symbol(const char *name) __attribute__((weak));

static _Atomic uint64_t scale_q32, mono_offset;
static _Atomic uint64_t window_begin_ns, window_width_ns;
struct pf_clock_pair { uint64_t mono_ns, tsc; };
struct pf_window { uint64_t w, t0, t1, tsc0, tsc1, skipped; };

static uint64_t mono_now(void)
{
    struct timespec ts;
    if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0)
        return 0;
    return (uint64_t)ts.tv_sec * NS_PER_S + (uint64_t)ts.tv_nsec;
}

static uint64_t tick(void)
{
    /* Same ordered invariant TSC used by the existing Venus metrics. */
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
    if (!scale)
        return 0; /* No capture before the cold calibration completes. */
    const uint64_t offset = atomic_load_explicit(&mono_offset, memory_order_relaxed);
    return offset + scaled_tick(tsc, scale);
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
/* Role IDs are stable across gpud and compositor streams; a string is
 * resolved only on the first active tick of each native thread. */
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
    { "pf-printer", 19, PF_COMP },
    { "comp-sampler", 20, PF_COMP }, { "comp-input", 21, PF_COMP },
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
    if (!(atomic_load_explicit(&enabled, memory_order_relaxed) & (1u << state.layer)))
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

static void sleep_ticks(uint64_t ticks)
{
    const uint64_t scale = atomic_load_explicit(&scale_q32, memory_order_relaxed);
    const uint64_t delay = scaled_tick(ticks, scale);

    sleep_ns(delay < NS_PER_MS ? NS_PER_MS : delay);
}

static void sleep_until_tsc(uint64_t deadline)
{
    uint64_t now;
    while ((now = ps5pf_tsc()) < deadline)
        sleep_ticks(deadline - now);
}

static uint64_t window_token(uint64_t w)
{
    return (uint64_t)(uint32_t)(w + 1) << 32;
}

static void append(struct pf_stream *stream, uint32_t kind, uint32_t tid,
                   uint64_t t0, uint64_t t1, uint64_t a, uint64_t b, uint64_t c)
{
    if (!t0)
        return;
    if (stream == &streams[PF_GPUD] &&
        (kind == 0x1115 || kind == 0x111a || kind == 0x1107)) {
        /* Register before checking the cursor. Closing waits for every
         * registered updater; one suspended across close cannot write to
         * the next window's table. */
        atomic_fetch_add_explicit(&aggregate_pending, 1, memory_order_seq_cst);
        const uint64_t active = atomic_load_explicit(&stream->cursor, memory_order_seq_cst);
        const uint64_t start = atomic_load_explicit(&window_begin_ns, memory_order_acquire);
        const uint64_t width = atomic_load_explicit(&window_width_ns, memory_order_relaxed);
        if ((active >> 32) && start && t0 - start < width) {
            if (kind == 0x1115) {
                const uint64_t duration = t1 >= t0 ? t1 - t0 : 0;
                const uint64_t wait = c < duration ? c : duration;
                const int summed = aggregate(lock_sums, (a << 32) | (uint32_t)b, t0,
                                             wait, duration - wait);
                atomic_fetch_sub_explicit(&aggregate_pending, 1, memory_order_release);
                if (summed && wait < 200000)
                    return;
            } else {
                const uint32_t original = kind;
                if (kind == 0x111a)
                    kind = 0x1106;
                if (t1 >= t0 && t1 - t0 < 100000) {
                    const int summed = aggregate(original == 0x1107 ? nested_sums : cmd_sums,
                                                 (uint32_t)c, t0, 0, t1 - t0);
                    atomic_fetch_sub_explicit(&aggregate_pending, 1, memory_order_release);
                    if (summed)
                        return;
                } else {
                    atomic_fetch_sub_explicit(&aggregate_pending, 1, memory_order_release);
                }
            }
        } else {
            atomic_fetch_sub_explicit(&aggregate_pending, 1, memory_order_release);
            if (kind == 0x111a)
                kind = 0x1106;
        }
    }
    const int priority = (kind >= 0x1200 && kind <= 0x1203) || kind == 0x1215;
    const int cpu = kind == PF_THR_CPU;
    _Atomic uint64_t *reservation = cpu ? &stream->cpu_cursor :
        priority ? &stream->priority_cursor : &stream->cursor;
    _Atomic unsigned *published = cpu ? &stream->cpu_completed :
        priority ? &stream->priority_completed : &stream->completed;
    uint64_t cursor = atomic_load_explicit(reservation, memory_order_acquire);
    const uint64_t token = cursor & ~UINT64_C(0xffffffff);
    if (!token)
        return;
    const uint64_t begin = atomic_load_explicit(&window_begin_ns, memory_order_relaxed);
    const uint64_t width = atomic_load_explicit(&window_width_ns, memory_order_relaxed);
    if (!begin || (t0 - begin >= width && t1 - begin >= width))
        return;
    for (;;) {
        const uint32_t index = (uint32_t)cursor;
        if ((cursor - index) != token || index == UINT32_MAX)
            return;
        if (atomic_compare_exchange_weak_explicit(reservation, &cursor, cursor + 1,
                                                  memory_order_acquire, memory_order_relaxed)) {
            const uint32_t limit = cpu ? PF_CPU_RESERVED : priority ? PF_GPU_RESERVED :
                stream == &streams[PF_GPUD] ? PF_EVENT_RECORDS : PF_NORMAL_RECORDS;
            if (index < limit) {
                stream->records[(cpu ? PF_NORMAL_RECORDS + PF_GPU_RESERVED :
                                 priority ? PF_NORMAL_RECORDS : 0) + index] =
                    (struct pf_record){ t0, t1 < t0 ? t0 : t1, kind, tid, a, b, c };
            } else if (kind <= PF_LAST_KIND) {
                atomic_fetch_add_explicit(&stream->drop[kind], 1, memory_order_relaxed);
            }
            atomic_fetch_add_explicit(published, 1, memory_order_release);
            return;
        }
    }
}

void ps5pf_rec(uint32_t kind, uint32_t tid, uint64_t t0, uint64_t t1,
               uint64_t a, uint64_t b, uint64_t c)
{
    append(&streams[kind >= 0x1300 && kind < 0x1500 ? PF_COMP : PF_GPUD], kind, tid, t0, t1, a, b, c);
}

void ps5pf_rec_comp(uint32_t kind, uint32_t tid, uint64_t t0, uint64_t t1,
                    uint64_t a, uint64_t b, uint64_t c)
{
    append(&streams[PF_COMP], kind, tid, t0, t1, a, b, c);
}

static const uint32_t kind_ids[] = {
#define PF_KIND(name, value, fields) value,
#include "pf_kinds_infra.h"
#include "pf_kinds_gpud.h"
#include "pf_kinds_virgl.h"
#include "pf_kinds_radv.h"
#include "pf_kinds_comp.h"
#include "pf_kinds_hcpu.h"
#undef PF_KIND
};

/* A drop entry is at most ",NNNN:NNNNNNNNNN". Allow a 200-byte win prefix;
 * continuation prefixes are shorter. */
enum {
    PF_MAX_HEADERS = 1 + (sizeof(kind_ids) / sizeof(kind_ids[0])) / ((PF_BARE_LINE - 200) / 16),
};
_Static_assert(PF_MAX_LINES >= PF_MAX_HEADERS + 1 && PF_MAX_LINES <= PF_RECORDS,
               "PF line budget must fit the window, clock and drop metadata");
/* Even if every reserved slot holds a maximal 70-byte record, plus ten
 * additional delta bytes each, all protected events fit the wire budget. */
_Static_assert((uint64_t)(PF_CPU_RESERVED + PF_GPU_RESERVED + PF_SUMMARY_RESERVED) * 80 <=
               (uint64_t)(PF_MAX_LINES - PF_MAX_HEADERS - 1) * (PF_PACKED_BYTES - 80),
               "PF transport must fit every CPU, GPU and summary record");

static void wait_inactive(void)
{
    for (;;) {
        const uint64_t phase = ps5pf_tsc() % PS5PF_PERIOD_TSC;
        if (phase >= PS5PF_WINDOW_TSC && phase < PS5PF_PERIOD_TSC - PF_PRINT_GUARD_TSC)
            return;
        const uint64_t delay = phase < PS5PF_WINDOW_TSC ? PS5PF_WINDOW_TSC - phase :
                               PS5PF_PERIOD_TSC - phase + PS5PF_WINDOW_TSC;
        sleep_ticks(delay);
    }
}

struct pf_dump {
    uint32_t end[PF_MAX_LINES];
    uint32_t lines, records, dropped;
    unsigned headers;
    char header[PF_MAX_HEADERS][PF_BARE_LINE + 1];
    uint64_t base;
};


static unsigned varint_bytes(uint64_t x)
{
    return x ? (70u - (unsigned)__builtin_clzll(x)) / 7u : 1u;
}

static unsigned record_bytes(const struct pf_record *r, uint64_t prev)
{
    return varint_bytes(r->t0 - prev) + varint_bytes(r->t1 - r->t0) +
           varint_bytes(r->kind) + varint_bytes(r->tid) +
           varint_bytes(r->a) + varint_bytes(r->b) + varint_bytes(r->c);
}

static void account_dropped(struct pf_stream *stream, uint32_t first, uint32_t end)
{
    for (; first < end; ++first) {
        const uint32_t kind = stream->records[first].kind;
        if (kind <= PF_LAST_KIND)
            atomic_fetch_add_explicit(&stream->drop[kind], 1, memory_order_relaxed);
        if ((first & 4095u) == 4095u)
            sleep_ns(NS_PER_MS);
    }
}

static void partition_dump(struct pf_dump *dump, struct pf_stream *stream,
                           uint32_t total, uint32_t stored, uint64_t t0)
{
    uint32_t n = stored;
    /* A shared scratch bank is allocated once on PF initialization. */
    struct pf_record *src = stream->records, *dst = scratch;
    for (uint32_t width = 1; width < n; width *= 2) {
        for (uint32_t first = 0; first < n; first += 2 * width) {
            uint32_t mid = first + width < n ? first + width : n;
            uint32_t end = first + 2 * width < n ? first + 2 * width : n;
            uint32_t left = first, right = mid;
            for (uint32_t i = first; i < end; ++i) {
                dst[i] = right == end || (left < mid && src[left].t0 <= src[right].t0)
                    ? src[left++] : src[right++];
                if ((i & 4095u) == 4095u)
                    sleep_ns(NS_PER_MS);
            }
        }
        struct pf_record *swap = src;
        src = dst;
        dst = swap;
    }
    if (src != stream->records) {
        for (uint32_t i = 0; i < n; ++i) {
            stream->records[i] = src[i];
            if ((i & 4095u) == 4095u)
                sleep_ns(NS_PER_MS);
        }
    }
    /* Reserve transport for thread CPU, GPU timing/calibration and summaries
     * before selecting ordinary records. A record is <=70 bytes, so a packed
     * line wastes <70 bytes; allow 10 more for resetting its first delta to
     * base. Another 10 per protected record covers ordinary interleaving. */
    const uint64_t wire_budget = (uint64_t)(PF_MAX_LINES - PF_MAX_HEADERS - 1) *
                                 (PF_PACKED_BYTES - 80);
    uint64_t protected_bytes = 0, previous = t0;
    uint32_t protected_count = 0;
    for (uint32_t i = 0; i < n; ++i) {
        const struct pf_record *r = &stream->records[i];
        if (r->kind == PF_THR_CPU || r->kind == 0x1118 || r->kind == 0x1119 ||
            r->kind == 0x111b || (r->kind >= 0x1200 && r->kind <= 0x1203) ||
            r->kind == 0x1215) {
            protected_bytes += record_bytes(r, previous);
            previous = r->t0;
            ++protected_count;
        }
    }
    const uint64_t protected_reserve = protected_bytes + 10 * (uint64_t)protected_count;
    uint64_t ordinary_budget = wire_budget > protected_reserve ?
                               wire_budget - protected_reserve : 0;
    previous = t0;
    uint32_t keep = 0;
    for (uint32_t i = 0; i < n; ++i) {
        const struct pf_record record = stream->records[i];
        const int protected = record.kind == PF_THR_CPU ||
            record.kind == 0x1118 || record.kind == 0x1119 || record.kind == 0x111b ||
            (record.kind >= 0x1200 && record.kind <= 0x1203) || record.kind == 0x1215;
        if (!protected) {
            const unsigned bytes = record_bytes(&record, previous);
            if (bytes > ordinary_budget) {
                if (record.kind <= PF_LAST_KIND)
                    atomic_fetch_add_explicit(&stream->drop[record.kind], 1, memory_order_relaxed);
                continue;
            }
            ordinary_budget -= bytes;
        }
        stream->records[keep++] = record;
        previous = record.t0;
    }
    n = keep;
    dump->lines = 0;
    dump->base = n ? stream->records[0].t0 : t0;
    unsigned used = 0;
    uint64_t prev = dump->base;
    uint32_t at = 0;
    for (; at < n; ++at) {
        const struct pf_record *r = &stream->records[at];
        unsigned len = record_bytes(r, prev);
        if (used + len > PF_PACKED_BYTES) {
            dump->end[dump->lines++] = at;
            if (dump->lines == PF_MAX_LINES - 2) {
                used = 0;
                break;
            }
            used = 0;
            len = record_bytes(r, dump->base);
        }
        used += len;
        prev = r->t0;
        if ((at & 4095u) == 4095u)
            sleep_ns(NS_PER_MS);
    }
    if (used)
        dump->end[dump->lines++] = at;
    dump->records = at;
    dump->dropped = total - at;
    account_dropped(stream, at, n);
}

static uint8_t *put_varint(uint8_t *dst, uint64_t v)
{
    while (v >= 128) {
        *dst++ = (uint8_t)((v & 127) | 128);
        v >>= 7;
    }
    *dst++ = (uint8_t)v;
    return dst;
}

static void base64_encode(char *dst, const uint8_t *src, size_t n)
{
    static const char digits[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    while (n >= 3) {
        const uint32_t x = (uint32_t)src[0] << 16 | (uint32_t)src[1] << 8 | src[2];
        *dst++ = digits[x >> 18];
        *dst++ = digits[(x >> 12) & 63];
        *dst++ = digits[(x >> 6) & 63];
        *dst++ = digits[x & 63];
        src += 3;
        n -= 3;
    }
    if (n) {
        const uint32_t x = (uint32_t)src[0] << 16 | (n == 2 ? (uint32_t)src[1] << 8 : 0);
        *dst++ = digits[x >> 18];
        *dst++ = digits[(x >> 12) & 63];
        *dst++ = n == 2 ? digits[(x >> 6) & 63] : '=';
        *dst++ = '=';
    }
    *dst = '\0';
}

static void print_packed(unsigned layer, uint64_t w, const struct pf_dump *dump, unsigned line)
{
    const uint32_t first = line ? dump->end[line - 1] : 0;
    const uint32_t end = dump->end[line];
    uint8_t bytes[PF_PACKED_BYTES];
    uint8_t *dst = bytes;
    uint64_t prev = dump->base;
    for (uint32_t i = first; i < end; ++i) {
        const struct pf_record *r = &streams[layer].records[i];
        dst = put_varint(dst, r->t0 - prev);
        dst = put_varint(dst, r->t1 - r->t0);
        dst = put_varint(dst, r->kind);
        dst = put_varint(dst, r->tid);
        dst = put_varint(dst, r->a);
        dst = put_varint(dst, r->b);
        dst = put_varint(dst, r->c);
        prev = r->t0;
    }
    char encoded[4 * ((PF_PACKED_BYTES + 2) / 3) + 1];
    base64_encode(encoded, bytes, (size_t)(dst - bytes));
    wait_inactive();
    ps5log("pfb %s w=%" PRIu64 " n=%" PRIu32 " %s", layers[layer], w, end - first, encoded);
}

static void format_headers(unsigned layer, const struct pf_window *win, struct pf_dump *dump)
{
    dump->headers = 1;
    char *line = dump->header[0];
    size_t start = (size_t)snprintf(line, PF_BARE_LINE + 1, "pf %s win w=%" PRIu64
                         " t0=%" PRIu64 " t1=%" PRIu64 " tsc0=%" PRIu64 " tsc1=%" PRIu64
                         " base=%" PRIu64 " recs=%" PRIu32 " dropped=%" PRIu32
                         " skipped=%" PRIu64 " drop=",
                         layers[layer], win->w, win->t0, win->t1, win->tsc0, win->tsc1,
                         dump->base, dump->records, dump->dropped, win->skipped);
    size_t pos = start;
    for (unsigned i = 0; i < sizeof(kind_ids) / sizeof(kind_ids[0]); ++i) {
        const uint32_t kind = kind_ids[i];
        const uint32_t count = atomic_load_explicit(&streams[layer].drop[kind], memory_order_relaxed);
        if (!count)
            continue;
        char entry[32];
        const size_t len = (size_t)snprintf(entry, sizeof(entry), "%" PRIu32 ":%" PRIu32, kind, count);
        if (pos + (pos != start) + len > PF_BARE_LINE) {
            line = dump->header[dump->headers++];
            start = (size_t)snprintf(line, PF_BARE_LINE + 1, "pf %s drop w=%" PRIu64 " drop=", layers[layer], win->w);
            pos = start;
        }
        if (pos != start)
            line[pos++] = ',';
        memcpy(line + pos, entry, len + 1);
        pos += len;
    }
    if (pos == start)
        strcpy(line + pos, "-");
}

static void finish_dump(unsigned layer, const struct pf_window *win, struct pf_dump *dump)
{
    for (;;) {
        format_headers(layer, win, dump);
        const unsigned packed_budget = PF_MAX_LINES - 1 - dump->headers;
        if (dump->lines <= packed_budget)
            break;
        /* Supplemental drop lines also use the budget. Trimming at a line
         * boundary can expose more dropped kinds, so budget again afterward. */
        const uint32_t keep = packed_budget ? dump->end[packed_budget - 1] : 0;
        account_dropped(&streams[layer], keep, dump->records);
        dump->dropped += dump->records - keep;
        dump->records = keep;
        dump->lines = packed_budget;
        if (!keep)
            dump->base = win->t0;
        sleep_ns(NS_PER_MS);
    }
    if (dump->dropped)
        for (unsigned i = 0; i < sizeof(kind_ids) / sizeof(kind_ids[0]); ++i)
            atomic_store_explicit(&streams[layer].drop[kind_ids[i]], 0, memory_order_relaxed);
}

static uint32_t drain_aggregates(struct pf_stream *stream)
{
    uint32_t summaries = 0;
    for (unsigned i = 0; i < PF_AGG_BUCKETS; ++i) {
        struct pf_aggregate *tables[] = { lock_sums, cmd_sums, nested_sums };
        for (unsigned which = 0; which < 3; ++which) {
            struct pf_aggregate *entry = &tables[which][i];
            const uint64_t key = atomic_load_explicit(&entry->key, memory_order_relaxed);
            if (!key)
                continue;
            const uint64_t count = atomic_load_explicit(&entry->count, memory_order_relaxed);
            if (count) {
                stream->records[PF_EVENT_RECORDS + summaries++] = (struct pf_record){
                    .t0 = atomic_load_explicit(&entry->first, memory_order_relaxed),
                    .t1 = atomic_load_explicit(&entry->first, memory_order_relaxed),
                    .kind = which == 0 ? 0x1118 : which == 1 ? 0x1119 : 0x111b,
                    .tid = which ? 0 : (uint32_t)count,
                    .a = key - 1,
                    .b = which ? count : atomic_load_explicit(&entry->wait, memory_order_relaxed),
                    .c = atomic_load_explicit(&entry->hold, memory_order_relaxed),
                };
            }
            atomic_store_explicit(&entry->key, 0, memory_order_relaxed);
            atomic_store_explicit(&entry->count, 0, memory_order_relaxed);
            atomic_store_explicit(&entry->first, 0, memory_order_relaxed);
            atomic_store_explicit(&entry->wait, 0, memory_order_relaxed);
            atomic_store_explicit(&entry->hold, 0, memory_order_relaxed);
        }
    }
    return summaries;
}
static void print_window(unsigned mask, const struct pf_window *win, struct pf_clock_pair clock)
{
    static struct pf_dump dump[PF_LAYERS];
    uint32_t attempts[PF_LAYERS], priority_attempts[PF_LAYERS] = {0}, cpu_attempts[PF_LAYERS] = {0};
    for (unsigned layer = 0; layer < PF_LAYERS; ++layer) {
        if (mask & (1u << layer)) {
            attempts[layer] = (uint32_t)atomic_exchange_explicit(&streams[layer].cursor, 0, memory_order_seq_cst);
            priority_attempts[layer] = (uint32_t)atomic_exchange_explicit(
                &streams[layer].priority_cursor, 0, memory_order_seq_cst);
            cpu_attempts[layer] = (uint32_t)atomic_exchange_explicit(
                &streams[layer].cpu_cursor, 0, memory_order_seq_cst);
        }
    }
    atomic_store_explicit(&window_begin_ns, 0, memory_order_release);
    for (unsigned layer = 0; layer < PF_LAYERS; ++layer) {
        if (!(mask & (1u << layer)))
            continue;
        /* Acquire publication from every successful reservation, including
         * overflow counts and writers preempted before storing their slot. */
        while (atomic_load_explicit(&streams[layer].completed, memory_order_acquire) != attempts[layer])
            sleep_ns(NS_PER_MS);
        while (atomic_load_explicit(&streams[layer].priority_completed, memory_order_acquire)
               != priority_attempts[layer])
            sleep_ns(NS_PER_MS);
        while (atomic_load_explicit(&streams[layer].cpu_completed, memory_order_acquire)
               != cpu_attempts[layer])
            sleep_ns(NS_PER_MS);
        uint32_t summaries = 0;
        if (layer == PF_GPUD) {
            while (atomic_load_explicit(&aggregate_pending, memory_order_acquire))
                sleep_ns(NS_PER_MS);
            summaries = drain_aggregates(&streams[layer]);
        }
        const uint32_t limit = layer == PF_GPUD ? PF_EVENT_RECORDS : PF_NORMAL_RECORDS;
        const uint32_t normal = attempts[layer] < limit ? attempts[layer] : limit;
        const uint32_t priority = priority_attempts[layer] < PF_GPU_RESERVED ?
            priority_attempts[layer] : PF_GPU_RESERVED;
        const uint32_t cpu = cpu_attempts[layer] < PF_CPU_RESERVED ?
            cpu_attempts[layer] : PF_CPU_RESERVED;
        if (summaries)
            memmove(streams[layer].records + normal,
                    streams[layer].records + PF_EVENT_RECORDS,
                    (size_t)summaries * sizeof(struct pf_record));
        if (priority)
            memmove(streams[layer].records + normal + summaries,
                    streams[layer].records + PF_NORMAL_RECORDS,
                    (size_t)priority * sizeof(struct pf_record));
        if (cpu)
            memmove(streams[layer].records + normal + summaries + priority,
                    streams[layer].records + PF_NORMAL_RECORDS + PF_GPU_RESERVED,
                    (size_t)cpu * sizeof(struct pf_record));
        partition_dump(&dump[layer], &streams[layer],
                       attempts[layer] + summaries + priority_attempts[layer] + cpu_attempts[layer],
                       normal + summaries + priority + cpu, win->t0);
        finish_dump(layer, win, &dump[layer]);
    }

    /* Both layers share one logger when gpud runs inside the compositor. */
    for (unsigned first = 0;; first += PF_PRINT_BATCH) {
        int more = 0;
        for (unsigned layer = 0; layer < PF_LAYERS; ++layer) {
            if (!(mask & (1u << layer)))
                continue;
            const struct pf_dump *const d = &dump[layer];
            const unsigned lines = d->headers + 1 + d->lines;
            for (unsigned i = first; i < lines && i < first + PF_PRINT_BATCH; ++i) {
                if (i < d->headers) {
                    wait_inactive();
                    ps5log("%s", d->header[i]);
                } else if (i == d->headers) {
                    wait_inactive();
                    ps5log("pf %s clock w=%" PRIu64 " mono_ns=%" PRIu64 " tsc=%" PRIu64,
                           layers[layer], win->w, clock.mono_ns, clock.tsc);
                } else {
                    print_packed(layer, win->w, d, i - d->headers - 1);
                }
            }
            more |= lines > first + PF_PRINT_BATCH;
        }
        if (!more)
            break;
        sleep_ns(PF_PRINT_PAUSE_NS);
    }
}

static void *worker(void *unused)
{
    (void)unused;
    struct sched_param requested = { .sched_priority = 760 }, actual;
    int policy;
    int rc = pthread_setschedparam(pthread_self(), SCHED_RR, &requested);
    if (!rc)
        rc = pthread_getschedparam(pthread_self(), &policy, &actual);
    if (rc || policy != SCHED_RR || actual.sched_priority != 760) {
        ps5log("pf printer disabled reason=priority");
        return NULL;
    }
    /* Like Venus ring timing, calibrate TSC deltas against elapsed host
     * monotonic time, not CPU core MHz. Refresh the offset between windows. */
    const struct pf_clock_pair start = clock_pair();
    sleep_ns(100 * NS_PER_MS);
    struct pf_clock_pair clock = clock_pair();
    if (!start.mono_ns || clock.mono_ns <= start.mono_ns || clock.tsc <= start.tsc) {
        ps5log("pf: could not calibrate host monotonic clock");
        return NULL;
    }
    const uint64_t scale = (uint64_t)((double)(clock.mono_ns - start.mono_ns) * 4294967296.0 /
                                     (double)(clock.tsc - start.tsc));
    atomic_store_explicit(&mono_offset, clock.mono_ns - scaled_tick(clock.tsc, scale), memory_order_relaxed);
    const uint64_t width = scaled_tick(PS5PF_WINDOW_TSC, scale);
    atomic_store_explicit(&window_width_ns, width, memory_order_relaxed);
    atomic_store_explicit(&scale_q32, scale, memory_order_release);

    void (*radv_drain)(void) = NULL;
    uint64_t previous_w = 0;
    int have_previous = 0;
    for (;;) {
        ps5pf_thread_cpu_tick("pf-printer");
        const uint64_t now = ps5pf_tsc();
        /* Never start a partial active window when the preceding print
         * crossed its reuse boundary. Count every whole skipped window. */
        const uint64_t w = now / PS5PF_PERIOD_TSC + 1;
        const uint64_t tsc0 = w * PS5PF_PERIOD_TSC;
        const uint64_t t0 = ps5pf_ns_from_tsc(tsc0);
        const uint64_t skipped = have_previous ? w - previous_w - 1 : 0;
        const struct pf_window win = { w, t0, t0 + width, tsc0, tsc0 + PS5PF_WINDOW_TSC, skipped };
        previous_w = w;
        have_previous = 1;
        atomic_store_explicit(&window_begin_ns, t0, memory_order_release);
        const unsigned mask = atomic_load_explicit(&enabled, memory_order_acquire);
        for (unsigned layer = 0; layer < PF_LAYERS; ++layer) {
            if (!(mask & (1u << layer)))
                continue;
            atomic_store_explicit(&streams[layer].completed, 0, memory_order_relaxed);
            atomic_store_explicit(&streams[layer].priority_completed, 0, memory_order_relaxed);
            atomic_store_explicit(&streams[layer].cpu_completed, 0, memory_order_relaxed);
            atomic_store_explicit(&streams[layer].cursor, window_token(w), memory_order_release);
            atomic_store_explicit(&streams[layer].priority_cursor, window_token(w), memory_order_release);
            atomic_store_explicit(&streams[layer].cpu_cursor, window_token(w), memory_order_release);
        }
        sleep_until_tsc(win.tsc1 + PF_CLOSE_GRACE_TSC);
        wait_inactive();
        /* Resolve late: a standalone gpud may have loaded the ICD after init. */
        if (!radv_drain && ps5wl_vulkan_symbol)
            radv_drain = (void (*)(void))ps5wl_vulkan_symbol("ps5wl_radv_pf_drain");
        if (!radv_drain)
            radv_drain = (void (*)(void))dlsym(RTLD_DEFAULT, "ps5wl_radv_pf_drain");
        if (radv_drain)
            radv_drain();
        if ((mask & (1u << PF_COMP)) && ps5wl_native_cpu_pf_drain)
            ps5wl_native_cpu_pf_drain(w, ps5pf_rec_comp);
        print_window(mask, &win, clock);

        do {
            clock = clock_pair();
            if (!clock.mono_ns)
                sleep_ns(NS_PER_MS);
        } while (!clock.mono_ns);
        atomic_store_explicit(&mono_offset, clock.mono_ns - scaled_tick(clock.tsc, scale), memory_order_relaxed);
    }
}

void ps5pf_init(const char *layer)
{
    const unsigned bit = !strcmp(layer, "gpud") ? 1u << PF_GPUD :
                         !strcmp(layer, "comp") ? 1u << PF_COMP : 0;
    if (!bit)
        return;
    const unsigned stream_id = bit == (1u << PF_GPUD) ? PF_GPUD : PF_COMP;
    pthread_mutex_lock(&init_lock);
    if (atomic_load_explicit(&enabled, memory_order_acquire) & bit) {
        pthread_mutex_unlock(&init_lock);
        return;
    }
    if (!scratch)
        scratch = malloc(sizeof(*scratch) * PF_RECORDS);
    if (scratch && !streams[stream_id].records)
        streams[stream_id].records = malloc(sizeof(struct pf_record) * PF_RECORDS);
    if (!scratch || !streams[stream_id].records) {
        ps5log("pf %s init failed rc=%d", layer, ENOMEM);
        if (!worker_started) {
            free(scratch);
            scratch = NULL;
        }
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
            free(streams[stream_id].records);
            streams[stream_id].records = NULL;
            free(scratch);
            scratch = NULL;
            ps5log("pf %s init failed rc=%d", layer, rc);
        } else {
            worker_started = 1;
        }
    }
    pthread_mutex_unlock(&init_lock);
}
#endif
