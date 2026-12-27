#define _GNU_SOURCE 1
#include "venus_metrics.h"
#include "venus_lanes.h"
#include "venus_streams.h"
#include "venus_place.h"
#include "../vtest/gpud_dispatch_trace.h"

#include <inttypes.h>
#include <pthread.h>
#include <sched.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/resource.h>
#include <unistd.h>
#include <time.h>
#if defined(PS5WL_PS5) || (PS5WL_PF && defined(__FreeBSD__))
#include <pthread_np.h>
#endif
#ifdef PS5WL_PS5
#include "ps5log.h"
#else
#define ps5log(...) do { fprintf(stderr, __VA_ARGS__); fputc('\n', stderr); } while (0)
#endif

#include "venus_pc_profile.h"

#define ELAPSED(end, start) ((end) > (start) ? (end) - (start) : UINT64_C(0))

_Thread_local struct venus_metrics *venus_ring_metrics;
_Thread_local struct venus_span *venus_stage_metrics;

#if PS5WL_PF
pthread_key_t gpud_pf_key;
atomic_bool gpud_pf_key_ready;
static pthread_once_t gpud_pf_key_once = PTHREAD_ONCE_INIT;

static void gpud_pf_create_key(void)
{
    if (pthread_key_create(&gpud_pf_key, free) == 0)
        atomic_store_explicit(&gpud_pf_key_ready, true, memory_order_release);
}

void gpud_pf_initialize(void)
{
    pthread_once(&gpud_pf_key_once, gpud_pf_create_key);
}

/* Cold thread entry only. No event hook attempts to allocate state. */
static struct gpud_pf_thread *gpud_pf_attach(uint32_t tid)
{
    if (!atomic_load_explicit(&gpud_pf_key_ready, memory_order_acquire)) return NULL;
    struct gpud_pf_thread *state = pthread_getspecific(gpud_pf_key);
    if (state) return state;
    state = calloc(1, sizeof(*state));
    if (!state) return NULL;
    state->tid = tid;
    if (pthread_setspecific(gpud_pf_key, state) != 0) {
        free(state);
        return NULL;
    }
    return state;
}

struct gpud_pf_thread *gpud_pf_thread_start(void)
{
#if defined(PS5WL_PS5) || defined(__FreeBSD__)
    return gpud_pf_attach(pthread_getthreadid_np());
#elif defined(__linux__)
    return gpud_pf_attach(gettid());
#else
    return gpud_pf_attach(0);
#endif
}
#endif

static const char *const stage_names[VENUS_STAGE_COUNT] = {
    "vkQueueSubmit_or_BindSparse", "vkWaitForFences", "vkWaitSemaphores", "vkDeviceWaitIdle",
    "vkAllocateMemory", "vkMemoryFd", "ioctl", "mmap", "anon_shmem",
};

static uint64_t time_ns(clockid_t clock_id)
{
    struct timespec ts;
    if (clock_gettime(clock_id, &ts) != 0) return 0;
    return (uint64_t)ts.tv_sec * UINT64_C(1000000000) + ts.tv_nsec;
}

uint64_t venus_mono_ns(void) { return time_ns(CLOCK_MONOTONIC); }

/* venus_tick() counts TSC cycles on x86-64, nanoseconds elsewhere. The ring
 * thread needs deadlines in ticks so its loop reads no clock syscall: convert
 * against a rate measured over ~2 ms the first time it is asked. */
#if defined(__x86_64__)
static pthread_once_t tick_rate_once = PTHREAD_ONCE_INIT;
static double tick_per_ns;

static void tick_rate_calibrate(void)
{
    const uint64_t ns0 = venus_mono_ns(), t0 = venus_tick();
    struct timespec nap = { .tv_sec = 0, .tv_nsec = 2000000 };
    nanosleep(&nap, NULL);
    const uint64_t ns1 = venus_mono_ns(), t1 = venus_tick();
    tick_per_ns = ns1 > ns0 && t1 > t0 ? (double)(t1 - t0) / (double)(ns1 - ns0) : 1.0;
}

uint64_t venus_ns_to_ticks(uint64_t ns)
{
    pthread_once(&tick_rate_once, tick_rate_calibrate);
    return (uint64_t)((double)ns * tick_per_ns);
}
#else
uint64_t venus_ns_to_ticks(uint64_t ns) { return ns; }
#endif

void venus_sparse_report(uint32_t ctx, struct venus_sparse_stats *s, bool final)
{
    const uint64_t version = atomic_load_explicit(&s->version, memory_order_relaxed);
    if (!final && version == atomic_load_explicit(&s->reported_version, memory_order_relaxed))
        return;
    const uint64_t now = venus_mono_ns();
    uint64_t last = atomic_load_explicit(&s->report_ns, memory_order_relaxed);
    if (!final && now - last < UINT64_C(5000000000))
        return;
    if (!final && !atomic_compare_exchange_strong_explicit(&s->report_ns, &last, now,
                                                           memory_order_relaxed, memory_order_relaxed))
        return;
    atomic_store_explicit(&s->reported_version, version, memory_order_relaxed);
    ps5log("gpud venus sparse ctx=%u final=%u bind_calls=%" PRIuFAST64
           " bind_entries=%" PRIuFAST64 " fence_submitted=%" PRIuFAST64
           " fence_completed=%" PRIuFAST64 " fence_timeouts=%" PRIuFAST64
           " last_submitted=%" PRIuFAST64 " last_completed=%" PRIuFAST64,
           ctx, final, atomic_load(&s->bind_calls), atomic_load(&s->bind_entries),
           atomic_load(&s->fence_submitted), atomic_load(&s->fence_completed),
           atomic_load(&s->fence_timeouts), atomic_load(&s->last_submitted),
           atomic_load(&s->last_completed));
}

void venus_sparse_lost(uint32_t ctx, struct venus_sparse_stats *s,
                       unsigned source, const char *call, uint64_t fence)
{
    const unsigned bit = 1u << source;
    if (!(atomic_fetch_or_explicit(&s->loss_sources, bit, memory_order_relaxed) & bit))
        ps5log("gpud venus device_lost ctx=%u source=%s fence=%" PRIu64, ctx, call, fence);
    atomic_fetch_add_explicit(&s->version, 1, memory_order_relaxed);
    venus_sparse_report(ctx, s, false);
}

uint64_t venus_thread_cpu_ns(void) { return time_ns(CLOCK_THREAD_CPUTIME_ID); }

static unsigned opcode_every;
static unsigned lane_mode, lane_context, stream_workers, nested_fast_mode = 2;

bool venus_cost_cpu;

static bool env_off(const char *name)
{
    const char *v = getenv(name);
    return v && v[0] == '0';
}

static bool env_on(const char *name)
{
    const char *v = getenv(name);
    return v && v[0] == '1';
}

unsigned venus_ring_opts;

unsigned venus_pipeline_workers(void)
{
    if (env_off("PS5WL_VENUS_PIPELINE_JOBS"))
        return 0;
    const char *v = getenv("PS5WL_VENUS_PIPELINE_WORKERS");
    unsigned n = v && *v ? (unsigned)strtoul(v, NULL, 10) : 3;
    return n > 8 ? 8 : n;
}

void venus_pjobs_report(uint32_t ctx, uint64_t ring, unsigned workers, const struct venus_pjob_stats *s)
{
    ps5log("gpud venus pjobs ctx=%u ring=%" PRIx64 " workers=%u jobs=%" PRIu64 " mib=%.1f run_ms=%.1f run_max_ms=%.1f queue_ms=%.1f queue_max_ms=%.1f max_queued=%u failed=%u"
           " touch_waits=%" PRIu64 " touch_ms=%.1f touch_max_ms=%.1f destroy_waits=%" PRIu64 " destroy_ms=%.1f destroy_max_ms=%.1f all_waits=%" PRIu64 " all_ms=%.1f"
           " full_waits=%" PRIu64 " inline=%" PRIu64 " inline_reply=%" PRIu64 " deferred_destroys=%" PRIu64,
           ctx, ring, workers, s->jobs, s->bytes / 1048576., s->run_ns / 1e6, s->run_max_ns / 1e6, s->queue_ns / 1e6, s->queue_max_ns / 1e6, s->max_queued, s->failed,
           s->touch_waits, s->touch_ns / 1e6, s->touch_max_ns / 1e6, s->destroy_waits, s->destroy_ns / 1e6, s->destroy_max_ns / 1e6, s->all_waits, s->all_ns / 1e6,
           s->full_waits, s->inline_commands, s->inline_reply, s->deferred);
}

void venus_profile_start(void)
{
    const char *cost_cpu = getenv("PS5WL_VENUS_COST_CPU");
    venus_cost_cpu = cost_cpu && cost_cpu[0] == '1';
    venus_ring_opts = (env_off("PS5WL_VENUS_LAZY_HEAD") ? VENUS_RING_NO_LAZY_HEAD : 0) |
                      (env_on("PS5WL_VENUS_RING_INPLACE") ? VENUS_RING_INPLACE : 0);
    unsigned every = 0, pc = 0, context = 0, lanes = 0, streams = 0, no_fast = 0;
    int given = 0; /* how many values the file or the environment carried */
    bool configured = false; /* a file or the environment said something, "0" included: that is not the default */
#ifdef PS5WL_PS5
    FILE *f = fopen("/data/inneros/venus-profile", "r");
    if (f) {
        configured = true;
        /* Optional fourth value: pool-width model (1) or opt-in workers (2).
         * Optional fifth: stream workers (2..8), 0 or 1 = off; absent = VENUS_STREAMS_DEFAULT_WORKERS, exclusive with lanes.
         * Optional sixth: 1 turns the nested fast path off (vkr_transport.c). */
        given = fscanf(f, "%u %u %u %u %u %u", &every, &pc, &context, &lanes, &streams, &no_fast);
        if (given < 1)
            every = pc = context = lanes = streams = no_fast = 0;
        fclose(f);
    }
#endif
    const char *env = getenv("PS5WL_VENUS_PROFILE");
    if (env) {
        configured = true;
        every = pc = context = lanes = streams = no_fast = 0;
        given = sscanf(env, "%u %u %u %u %u %u", &every, &pc, &context, &lanes, &streams, &no_fast);
        if (given < 1)
            every = pc = context = lanes = streams = no_fast = 0;
    }
    /* The profile is always on unless told otherwise (as power_trace is): timing of one batch in VENUS_DEFAULT_OPCODE_EVERY (the compile rings, which batch rarely,
     * are timed in full: venus_metrics_start) and the PC sampler over every ring (venus_pc_profile.h), about 125 samples a second in all, each a signal to a
     * thread inside a batch.  PS5WL_VENUS_PROFILE=0 (or the file) turns both off; INNEROS_PF with no "venus" does too. */
    if (!configured) {
        every = VENUS_DEFAULT_OPCODE_EVERY;
        pc = 1;
    }
    /* Lanes are an execution mode, not a profiler: honour them even when the
     * Venus profiling gate is off. Only timing and PC sampling need the gate. */
    bool profiling = PS5WL_PROFILING;
#if PS5WL_PF
    profiling = ps5pf_enabled("venus");
#endif
    if (profiling) {
        opcode_every = every >= 2 && every <= 65536 ? every : 0;
        if (opcode_every) ps5log("gpud venus timing enabled one batch in %u", opcode_every);
        if (pc == 1) venus_pc_start(context);
    }
    lane_mode = lanes <= 2 ? lanes : 0;
    lane_context = context;
    /* Like lanes, an execution mode: honoured with profiling off. One worker
     * only moves the work to another thread, so it counts as off. The workers are the default: a profile that names
     * no fifth value gets VENUS_STREAMS_DEFAULT_WORKERS, a fifth value of 0 or 1 turns them off. */
    if (given < 5)
        streams = VENUS_STREAMS_DEFAULT_WORKERS;
    stream_workers = !lane_mode && streams >= 2 && streams <= VENUS_STREAMS_MAX_WORKERS ? streams : 0;
    nested_fast_mode = no_fast == 1 ? 0 : no_fast == 2 ? 1 : 2;
    ps5log("gpud venus lanes mode=%u context=%u profiling=%d streams=%u nested_fast=%u", lane_mode,
           lane_context, profiling, stream_workers, nested_fast_mode);
}

unsigned venus_lane_mode(uint32_t context)
{
    return !lane_context || lane_context == context ? lane_mode : 0;
}

unsigned venus_stream_workers(uint32_t context)
{
    return !lane_context || lane_context == context ? stream_workers : 0;
}

unsigned venus_nested_fast(uint32_t context)
{
    return !lane_context || lane_context == context ? nested_fast_mode : 2;
}

void venus_profile_stop(void)
{
    venus_pc_stop();
}

static uint64_t head_percentile_us(const struct venus_lane_stats *s, unsigned total, unsigned pc)
{
    const uint64_t rank = ((uint64_t)total * pc + 99) / 100;
    unsigned sum = 0;
    for (unsigned i = 0; i < VENUS_HEAD_LAG_BINS - 1; i++) {
        sum += s->head_lag[i];
        if (sum >= rank) return UINT64_C(1) << i;
    }
    return (s->head_max_ns + 999) / 1000;
}

void venus_lane_report(uint32_t context, uint64_t ring, unsigned mode,
                       const struct venus_lane_stats *stats)
{
    if (!stats->waves) return;
    unsigned samples = 0;
    for (unsigned i = 0; i < VENUS_HEAD_LAG_BINS; i++) samples += stats->head_lag[i];
    ps5log("gpud venus lanes ctx=%u ring=%" PRIx64 " mode=%u waves=%" PRIu64
           " two_pools=%" PRIu64 " jobs=%" PRIu64 " jobs_two_pools=%" PRIu64
           " max_jobs=%u head_samples=%u head_p50_bound_us=%" PRIu64 " head_p99_bound_us=%" PRIu64,
           context, ring, mode, stats->waves, stats->wide, stats->jobs, stats->wide_jobs,
           stats->max_jobs, samples, samples ? head_percentile_us(stats, samples, 50) : 0,
           samples ? head_percentile_us(stats, samples, 99) : 0);
}

void venus_stream_report(uint32_t context, uint64_t ring, const struct venus_stream_stats *s)
{
    ps5log("gpud venus streams ctx=%u ring=%" PRIx64 " workers=%u jobs=%" PRIu64
           " aborted=%" PRIu64 " kib=%" PRIu64 " max_inflight=%u inline=%" PRIu64
           " (reply=%" PRIu64 " oversize=%" PRIu64 " ineligible=%" PRIu64
           " secondary=%" PRIu64 ") touches=%" PRIu64 "/%" PRIu64 " joins=%" PRIu64
           "/%" PRIu64 " submit_destroy ordered_waits=%" PRIu64 " join_waits=%" PRIu64
           " set_misses=%" PRIu64 " wait_us=%" PRIu64 " busy_us=%" PRIu64 " heads=%" PRIu64,
           context, ring, s->workers, s->jobs, s->aborted, s->bytes >> 10, s->max_inflight,
           s->inline_streams, s->inline_reply, s->inline_oversize, s->inline_ineligible,
           s->inline_secondary, s->touch_waits, s->touches, s->joins_submit, s->joins_destroy,
           s->ordered_waits, s->join_waits, s->soft_set_misses, s->wait_ns / 1000,
           s->busy_ns / 1000, s->publishes);
    /* Where the workers' jobs ended, all workers together since the scheduler started: a job that ended on another CPU than the worker's last one is a
     * migration, on another CCX a cross-CCX one (venus_place.h). */
    char place[240];
    venus_place_tally_format(&s->workers_place, s->up_ns / 1e9, place, sizeof(place));
    ps5log("gpud venus workers place ctx=%u ring=%" PRIx64 " up_s=%.1f%s", context, ring, s->up_ns / 1e9, place);
}

/* TSC deltas are calibrated to this window's monotonic interval rather than
 * using core clock frequency. 0 denotes an unavailable calibration. */
static uint64_t tick_us(uint64_t ticks, double scale)
{
    return (uint64_t)(ticks * scale + 0.5);
}

static void report_span(char *out, size_t cap, const struct venus_span *s, double scale)
{
    snprintf(out, cap, "%u/%" PRIu64 "/%" PRIu64, s->count, tick_us(s->ticks, scale), tick_us(s->max, scale));
}

static void ring_report_stages(const struct venus_metrics *m, double scale)
{
    char line[560];
    size_t at = 0;
    for (unsigned i = 0; i < VENUS_STAGE_COUNT; i++) {
        if (!m->stage[i].count) continue;
        char span[72];
        report_span(span, sizeof(span), &m->stage[i], scale);
        if (sizeof(line) - at < 104) {
            ps5log("gpud venus stage ctx=%u ring=%" PRIx64 " cnt/total_us/max_us%s", m->ctx_id, m->ring_id, line);
            at = 0;
        }
        at += snprintf(line + at, sizeof(line) - at, " %s=%s", stage_names[i], span);
    }
    if (at) ps5log("gpud venus stage ctx=%u ring=%" PRIx64 " cnt/total_us/max_us%s", m->ctx_id, m->ring_id, line);
}

static void ring_report_cost(const struct venus_metrics *m, double scale)
{
    static const char *const names[VENUS_COST_COUNT] = {
        "allocate", "wrappers", "allocate_native", "publish", "reset", "reset_native",
        "unpublish", "update", "update_native",
    };
    for (unsigned i = 0; i < VENUS_COST_COUNT; i++) {
        const struct venus_cost *s = &m->cost[i];
        if (!s->wall.count) continue;
        ps5log("gpud venus descriptor ctx=%u ring=%" PRIx64 " phase=%s count=%u wall_ns=%" PRIu64
               " cpu_count=%u cpu_ns=%" PRIu64, m->ctx_id, m->ring_id, names[i], s->wall.count,
               (uint64_t)(s->wall.ticks * (scale * 1000.) + 0.5), s->cpu.count, s->cpu.ticks);
    }
}

void venus_command_end(struct venus_metrics *m, bool nested, unsigned op, uint64_t start, uint64_t end)
{
    const uint64_t elapsed = ELAPSED(end, start);
    if (op >= VENUS_OPCODE_COUNT) op = VENUS_OPCODE_COUNT;
    venus_span_add(&m->op[nested][op], elapsed);

    struct venus_slow_cmd *top = m->slow[nested];
    if (elapsed <= top[VENUS_TOP - 1].ticks) return;
    unsigned i = VENUS_TOP - 1;
    for (; i && elapsed > top[i - 1].ticks; i--) top[i] = top[i - 1];
    top[i] = (struct venus_slow_cmd){ elapsed, end, m->seqno, m->pending_bytes, op };
}

struct sched_sample { uint64_t cpu, voluntary, involuntary, user_us, sys_us, minflt, majflt; bool switches; };
static struct sched_sample sample_sched(void)
{
    struct sched_sample s = { .cpu = venus_thread_cpu_ns() };
#ifdef RUSAGE_THREAD
    struct rusage usage;
    if (getrusage(RUSAGE_THREAD, &usage) == 0) {
        s.switches = true;
        s.voluntary = usage.ru_nvcsw;
        s.involuntary = usage.ru_nivcsw;
        s.user_us = (uint64_t)usage.ru_utime.tv_sec * 1000000u + (uint64_t)usage.ru_utime.tv_usec;
        s.sys_us = (uint64_t)usage.ru_stime.tv_sec * 1000000u + (uint64_t)usage.ru_stime.tv_usec;
        s.minflt = (uint64_t)usage.ru_minflt;
        s.majflt = (uint64_t)usage.ru_majflt;
    }
#endif
    return s;
}

static void begin_window(struct venus_metrics *m, uint64_t now_ns, uint64_t tick, struct sched_sample sched)
{
    m->start_ns = now_ns;
    m->start_tick = tick;
    m->start_cpu = sched.cpu;
    m->start_block = sched.voluntary;
    m->start_switch = sched.involuntary;
    m->start_user_us = sched.user_us;
    m->start_sys_us = sched.sys_us;
    m->start_minflt = sched.minflt;
    m->start_majflt = sched.majflt;
    m->cpu_valid = sched.cpu != 0;
    m->sched_valid = sched.switches;
}

void venus_log_sched(const char *role, uint32_t ctx, uint64_t ring, uint32_t capacity)
{
    struct sched_param param = {0};
    int policy = 0;
    const int prio_rc = pthread_getschedparam(pthread_self(), &policy, &param);
    uint64_t mask = 0;
    size_t affinity_size = 0;
    const int affinity_rc = venus_place_get(&mask, &affinity_size) ? 0 : -1;
#ifdef PS5WL_PS5
    const int tid = pthread_getthreadid_np();
#elif defined(__linux__)
    const int tid = gettid();
#else
    const int tid = -1;
#endif
#if PS5WL_PF
    /* The vtest caller already registered at worker entry. Renderer context
     * and ring workers use this existing startup hook. */
    if (strcmp(role, "vtest") != 0) gpud_pf_attach(tid > 0 ? (uint32_t)tid : 0);
#endif
    ps5log("gpud venus sched role=%s tid=%d ctx=%u ring=%" PRIx64 " cap=%u policy_rc=%d policy=%d priority=%d affinity_rc=%d affinity_size=%zu cpuset_low64=%" PRIx64,
           role, tid, ctx, ring, capacity, prio_rc, policy, param.sched_priority, affinity_rc, affinity_size, mask);
}

void venus_metrics_start(struct venus_metrics *m)
{
    venus_log_sched("ring", m->ctx_id, m->ring_id, m->capacity);
    const struct sched_sample sched = sample_sched();
    const uint64_t now_ns = venus_mono_ns();
    begin_window(m, now_ns, venus_tick(), sched);
    venus_ring_metrics = m;
    /* A ring that batches rarely (the 16 KiB compile rings: a batch is a pipeline compile) is timed in full: one batch in N would miss most of it. */
    m->opcode_every = opcode_every && m->capacity < 65536 ? 1 : opcode_every;
    venus_pc_register(m);
    m->inl_slow_ticks = venus_ns_to_ticks(1000000);
}

static void report_commands(const struct venus_metrics *m, double scale, unsigned nested)
{
    char line[560];
    size_t at = 0;
    for (unsigned op = 0; op <= VENUS_OPCODE_COUNT; op++) {
        if (!m->op[nested][op].count) continue;
        char span[72];
        report_span(span, sizeof(span), &m->op[nested][op], scale);
        if (sizeof(line) - at < 84) {
            ps5log("gpud venus sampled_ops ctx=%u ring=%" PRIx64 " nested=%u opcode=cnt/total_us/max_us%s", m->ctx_id, m->ring_id, nested, line);
            at = 0;
        }
        at += snprintf(line + at, sizeof(line) - at, " %u=%s", op, span);
    }
    if (at) ps5log("gpud venus sampled_ops ctx=%u ring=%" PRIx64 " nested=%u opcode=cnt/total_us/max_us%s", m->ctx_id, m->ring_id, nested, line);
    at = 0;
    for (unsigned i = 0; i < VENUS_TOP && m->slow[nested][i].ticks; i++) {
        const struct venus_slow_cmd *s = &m->slow[nested][i];
        /* end_ns uses this window's monotonic calibration; not a guest clock. */
        const uint64_t end_ns = m->start_ns + (uint64_t)(ELAPSED(s->end, m->start_tick) * scale * 1000.);
        at += snprintf(line + at, sizeof(line) - at, " %u/%" PRIu64 "/%" PRIu64 "/%u/%u",
                       s->op, tick_us(s->ticks, scale), end_ns, s->seqno, s->bytes);
    }
    if (at) ps5log("gpud venus sampled_slow ctx=%u ring=%" PRIx64 " nested=%u op/us/end_mono_ns/head_seqno/batch_bytes%s",
                   m->ctx_id, m->ring_id, nested, line);
}


/* Where the ring thread's batches ended (rdtscp's CPU number) in the window: batches / busy microseconds / KiB, per CPU. A thread the scheduler
 * moves about shows several, and a CPU whose microseconds per KiB are worse than the others' is a slower one (an SMT sibling at work).  Then the
 * same by CCX (the L3 the CPU shares, venus_place.h; "?" a CPU whose CCX no thread has learned), and how often the thread changed CPU and CCX
 * in the window (migrations, per second, and the share of them that crossed a CCX): the check that the placement keeps the ring in one CCX. */
static void ring_report_cpus(const struct venus_metrics *m, double scale, uint64_t elapsed_ns)
{
    char line[480], ccxs[160], tally[240];
    size_t at = 0, cat = 0;
    uint64_t busy[VENUS_TALLY_CCX + 1] = {0}, kib[VENUS_TALLY_CCX + 1] = {0}, batches[VENUS_TALLY_CCX + 1] = {0};
    for (unsigned i = 0; i < VENUS_CPU_SLOTS; i++) {
        const struct venus_cpu_stat *s = &m->cpu[i];
        if (!s->batches) continue;
        const unsigned ccx = venus_topo_ccx(i);
        const unsigned slot = ccx == VENUS_TOPO_NONE ? VENUS_TALLY_CCX : ccx < VENUS_TALLY_CCX ? ccx : VENUS_TALLY_CCX - 1;
        batches[slot] += s->batches;
        busy[slot] += (uint64_t)(s->ticks * scale + .5);
        kib[slot] += s->bytes >> 10;
        if (sizeof(line) - at < 64) continue;
        at += snprintf(line + at, sizeof(line) - at, " %u=%" PRIu64 "/%" PRIu64 "/%" PRIu64, i, s->batches,
                       (uint64_t)(s->ticks * scale + .5), s->bytes >> 10);
    }
    for (unsigned c = 0; c <= VENUS_TALLY_CCX && sizeof(ccxs) - cat > 48; c++) {
        if (!batches[c]) continue;
        if (c == VENUS_TALLY_CCX)
            cat += snprintf(ccxs + cat, sizeof(ccxs) - cat, " ?=%" PRIu64 "/%" PRIu64 "/%" PRIu64, batches[c], busy[c], kib[c]);
        else
            cat += snprintf(ccxs + cat, sizeof(ccxs) - cat, " %u=%" PRIu64 "/%" PRIu64 "/%" PRIu64, c, batches[c], busy[c], kib[c]);
    }
    venus_place_tally_format(&m->place, elapsed_ns / 1e9, tally, sizeof(tally));
    if (at)
        ps5log("gpud venus cpus ctx=%u ring=%" PRIx64 " cpu=batches/busy_us/kib%s ccx=batches/busy_us/kib%s place:%s", m->ctx_id, m->ring_id, line, ccxs, tally);
}

static void ring_report(const struct venus_metrics *m, uint64_t now_ns, uint64_t tick, struct sched_sample sched, bool final)
{
    const uint64_t elapsed = ELAPSED(now_ns, m->start_ns);
    const uint64_t cycles = ELAPSED(tick, m->start_tick);
    if (elapsed && cycles) {
        const double scale = (double)elapsed / 1000. / cycles;
        char batch[72], notify[72];
        report_span(batch, sizeof(batch), &m->batch, scale);
        report_span(notify, sizeof(notify), &m->notify, scale);
        ps5log("gpud venus ring ctx=%u ring=%" PRIx64 " final=%u end_mono_ns=%" PRIu64 " wall_us=%" PRIu64 " cpu_us=%" PRId64
               " vcsw=%" PRId64 " ivcsw=%" PRId64 " cap=%u bytes=%" PRIu64
               " max_bytes=%u near_full=%u top=%" PRIu64 " nested=%" PRIu64 " max_batch_cmds=%u cnt/total_us/max_us batch_wall=%s notify_pickup=%s sampled_batches=%u opcode_every=%u user_us=%" PRId64 " sys_us=%" PRId64 " minflt=%" PRId64 " majflt=%" PRId64 " replies=%" PRIu64,
               m->ctx_id, m->ring_id, final, now_ns, elapsed / 1000,
               m->cpu_valid && sched.cpu ? (int64_t)(ELAPSED(sched.cpu, m->start_cpu) / 1000) : INT64_C(-1),
               m->sched_valid && sched.switches ? (int64_t)ELAPSED(sched.voluntary, m->start_block) : INT64_C(-1),
               m->sched_valid && sched.switches ? (int64_t)ELAPSED(sched.involuntary, m->start_switch) : INT64_C(-1),
               m->capacity, m->bytes, m->max_bytes, m->near_full, m->top, m->nested,
               m->max_commands, batch, notify, m->sampled_batches, m->opcode_every,
               /* where the CPU went: user vs system (page faults, mmap, the kernel side of a mutex) and the thread's faults; -1 without RUSAGE_THREAD */
               m->sched_valid && sched.switches ? (int64_t)ELAPSED(sched.user_us, m->start_user_us) : INT64_C(-1),
               m->sched_valid && sched.switches ? (int64_t)ELAPSED(sched.sys_us, m->start_sys_us) : INT64_C(-1),
               m->sched_valid && sched.switches ? (int64_t)ELAPSED(sched.minflt, m->start_minflt) : INT64_C(-1),
               m->sched_valid && sched.switches ? (int64_t)ELAPSED(sched.majflt, m->start_majflt) : INT64_C(-1),
               m->replies);
        ring_report_cpus(m, scale, elapsed);
        if (m->inl_count)
            ps5log("gpud venus inline ctx=%u ring=%" PRIx64 " cmds=%" PRIu64 " total_us=%.0f max_us=%.0f max_op=%u over1ms=%" PRIu64 " over1ms_us=%.0f", m->ctx_id, m->ring_id, m->inl_count,
                   m->inl_ticks * scale, m->inl_max * scale, m->inl_max_op, m->inl_over, m->inl_over_ticks * scale);
        if (m->sampled_batches) {
            report_commands(m, scale, false);
            report_commands(m, scale, true);
            ring_report_stages(m, scale);
            ring_report_cost(m, scale);
        }
    }
}

#ifdef PS5WL_PS5
/* The logger may write to a slow sink. Only the existing vtest watchdog
 * formats/reports live windows; the decoder does not wait for a free slot. */
enum { RING_FREE, RING_WRITING, RING_READY, RING_SLOT_COUNT = 16 };
struct ring_snapshot {
    atomic_uint state;
    struct venus_metrics data;
    uint64_t ns, tick;
    struct sched_sample sched;
};
static struct ring_snapshot snapshots[RING_SLOT_COUNT];
static atomic_uint dropped_windows;

static void queue_report(const struct venus_metrics *m, uint64_t ns, uint64_t tick, struct sched_sample sched)
{
    for (unsigned i = 0; i < RING_SLOT_COUNT; i++) {
        struct ring_snapshot *s = &snapshots[i];
        unsigned free = RING_FREE;
        if (!atomic_compare_exchange_strong_explicit(&s->state, &free, RING_WRITING,
                                                     memory_order_acquire, memory_order_relaxed))
            continue;
        s->data = *m;
        s->ns = ns;
        s->tick = tick;
        s->sched = sched;
        atomic_store_explicit(&s->state, RING_READY, memory_order_release);
        return;
    }
    atomic_fetch_add_explicit(&dropped_windows, 1, memory_order_relaxed);
}

void venus_metrics_drain(void)
{
    for (unsigned i = 0; i < RING_SLOT_COUNT; i++) {
        struct ring_snapshot *s = &snapshots[i];
        if (atomic_load_explicit(&s->state, memory_order_acquire) != RING_READY)
            continue;
        ring_report(&s->data, s->ns, s->tick, s->sched, false);
        atomic_store_explicit(&s->state, RING_FREE, memory_order_release);
    }
    const unsigned dropped = atomic_exchange_explicit(&dropped_windows, 0, memory_order_relaxed);
    if (dropped) ps5log("gpud venus ring dropped_windows=%u", dropped);
}
#endif

static atomic_uint_fast64_t fe_ring_near_full, fe_ring_batches;
static atomic_uint fe_ring_max_cmd;

void venus_fe_ring_stats(struct venus_fe_ring *out)
{
    out->near_full = atomic_load_explicit(&fe_ring_near_full, memory_order_relaxed);
    out->batches = atomic_load_explicit(&fe_ring_batches, memory_order_relaxed);
    out->max_cmd_bytes = atomic_load_explicit(&fe_ring_max_cmd, memory_order_relaxed);
}

void venus_metrics_flush(struct venus_metrics *m, uint64_t now_ns, bool final)
{
    atomic_fetch_add_explicit(&fe_ring_near_full, m->near_full, memory_order_relaxed);
    atomic_fetch_add_explicit(&fe_ring_batches, m->batch.count, memory_order_relaxed);
    unsigned seen = atomic_load_explicit(&fe_ring_max_cmd, memory_order_relaxed);
    while (m->max_bytes > seen &&
           !atomic_compare_exchange_weak_explicit(&fe_ring_max_cmd, &seen, m->max_bytes,
                                                  memory_order_relaxed, memory_order_relaxed)) {}
    const uint64_t tick = venus_tick();
    if (m->batch.count) {
        const struct sched_sample sched = sample_sched();
#ifdef PS5WL_PS5
        if (!final) queue_report(m, now_ns, tick, sched);
        else
#endif
            ring_report(m, now_ns, tick, sched, final);
    }
    if (final) {
        venus_pc_unregister();
        venus_ring_metrics = NULL;
        return;
    }
    m->batch = m->notify = (struct venus_span){0};
    m->bytes = m->top = m->nested = 0;
    m->max_bytes = m->max_commands = m->near_full = 0;
    memset(m->cpu, 0, sizeof(m->cpu));
    m->inl_count = m->inl_ticks = m->inl_max = m->inl_over = m->inl_over_ticks = 0;
    m->inl_max_op = 0;
    m->replies = 0;
    { const unsigned last = m->place.last_plus1; memset(&m->place, 0, sizeof(m->place)); m->place.last_plus1 = last; }
    if (m->sampled_batches) {
        memset(m->op, 0, sizeof(m->op));
        memset(m->stage, 0, sizeof(m->stage));
        memset(m->cost, 0, sizeof(m->cost));
        memset(m->slow, 0, sizeof(m->slow));
        m->sampled_batches = 0;
    }
    /* Keep printing/zeroing outside the next utilization window. */
    const struct sched_sample sched = sample_sched();
    now_ns = venus_mono_ns();
    begin_window(m, now_ns, venus_tick(), sched);
}

#define BLOB_SLOTS 32
struct blob_window {
    uint32_t ctx, max_res, failed;
    uint64_t ns, tick, bytes, max_size;
    struct venus_span total, phase[VENUS_BLOB_PHASE_COUNT], stage[VENUS_STAGE_COUNT];
};
static struct blob_window blobs[2][BLOB_SLOTS];
static pthread_mutex_t blob_lock = PTHREAD_MUTEX_INITIALIZER;

static void blob_report(enum venus_blob_layer layer, const struct blob_window *w,
                        uint64_t now_ns, uint64_t tick)
{
    if (!w->total.count) return;
    const uint64_t elapsed = ELAPSED(now_ns, w->ns), cycles = ELAPSED(tick, w->tick);
    if (!elapsed || !cycles) return;
    const double scale = (double)elapsed / 1000. / cycles;
    char span[VENUS_BLOB_PHASE_COUNT + 1][72];
    report_span(span[0], sizeof(span[0]), &w->total, scale);
    for (unsigned i = 0; i < VENUS_BLOB_PHASE_COUNT; i++) report_span(span[i+1], sizeof(span[i+1]), &w->phase[i], scale);
    ps5log("gpud venus blob layer=%s ctx=%u bytes=%" PRIu64 " fail=%u slow_res=%u slow_size=%" PRIu64
           " cnt/total_us/max_us total=%s lock=%s prep=%s %s=%s %s=%s register=%s",
           layer == VENUS_BLOB_CORE ? "core" : "renderer", w->ctx, w->bytes, w->failed, w->max_res, w->max_size,
           span[0], span[1], span[2], layer == VENUS_BLOB_CORE ? "send" : "create", span[3],
           layer == VENUS_BLOB_CORE ? "recv" : "reply", span[4], span[5]);
    for (unsigned i = 0; i < VENUS_STAGE_COUNT; i++) if (w->stage[i].count) {
        report_span(span[0], sizeof(span[0]), &w->stage[i], scale);
        ps5log("gpud venus blob stage ctx=%u %s cnt/total_us/max_us=%s", w->ctx, stage_names[i], span[0]);
    }
}

void venus_blob_record(enum venus_blob_layer layer, uint32_t ctx, uint32_t res,
                       uint64_t bytes, bool ok, uint64_t begin, uint64_t end,
                       const uint64_t phases[VENUS_BLOB_PHASE_COUNT], const struct venus_span *stages)
{
    const uint64_t now_ns = venus_mono_ns();
    const uint64_t tick = venus_tick();
    struct blob_window old = {0};
    GPUD_PF_LOCK(&blob_lock, GPUD_LOCK_METRICS_BLOB, ctx);
    struct blob_window *slot = blobs[layer], *least = slot;
    unsigned i = 0;
    for (; i < BLOB_SLOTS && slot[i].ctx != ctx; i++)
        if (slot[i].ns < least->ns) least = &slot[i];
    struct blob_window *w = i == BLOB_SLOTS ? least : &slot[i];
    if (w->ctx != ctx || !w->ns || ELAPSED(now_ns, w->ns) >= VENUS_INTERVAL_NS) {
        if (w->total.count) old = *w;
        *w = (struct blob_window){ .ctx = ctx, .ns = now_ns, .tick = tick };
    }
    const uint64_t duration = ELAPSED(end, begin);
    if (duration > w->total.max) { w->max_res = res; w->max_size = bytes; }
    venus_span_add(&w->total, duration);
    w->bytes += bytes;
    w->failed += !ok;
    for (i = 0; i < VENUS_BLOB_PHASE_COUNT; i++) if (phases[i]) venus_span_add(&w->phase[i], phases[i]);
    if (stages) for (i = 0; i < VENUS_STAGE_COUNT; i++) {
        struct venus_span *sum = &w->stage[i];
        sum->count += stages[i].count;
        sum->ticks += stages[i].ticks;
        if (sum->max < stages[i].max) sum->max = stages[i].max;
    }
    GPUD_PF_UNLOCK(&blob_lock, GPUD_LOCK_METRICS_BLOB);
    blob_report(layer, &old, now_ns, tick);
}

void venus_blob_flush(enum venus_blob_layer layer, uint32_t ctx)
{
    struct blob_window old = {0};
    pthread_mutex_lock(&blob_lock);
    for (unsigned i = 0; i < BLOB_SLOTS; i++) if (blobs[layer][i].ctx == ctx) {
        old = blobs[layer][i];
        blobs[layer][i] = (struct blob_window){0};
        break;
    }
    pthread_mutex_unlock(&blob_lock);
    const uint64_t now_ns = venus_mono_ns();
    blob_report(layer, &old, now_ns, venus_tick());
}
