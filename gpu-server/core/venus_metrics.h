#ifndef PS5WL_VENUS_METRICS_H
#define PS5WL_VENUS_METRICS_H

#include <stdint.h>
#include <stdbool.h>
#include <stdatomic.h>
#include <stddef.h>

#include "venus_place.h"

/* 0 (the release build profile, INNEROS_PROFILE=release): the Venus rings are neither timed nor sampled. */
#ifndef PS5WL_PROFILING
#define PS5WL_PROFILING 1
#endif

#define VENUS_INTERVAL_NS UINT64_C(15000000000)
/* Per-context native queue progress, read without taking renderer locks. */
struct venus_sparse_stats {
    atomic_uint_fast64_t bind_calls, bind_entries;
    atomic_uint_fast64_t fence_submitted, fence_completed, fence_timeouts;
    atomic_uint_fast64_t last_submitted, last_completed;
    atomic_uint_fast64_t version, reported_version, report_ns;
    atomic_uint loss_sources;
};
void venus_sparse_report(uint32_t ctx, struct venus_sparse_stats *stats, bool final);
void venus_sparse_lost(uint32_t ctx, struct venus_sparse_stats *stats,
                       unsigned source, const char *call, uint64_t fence);


/* Matches vn_dispatch_table, checked at its ring call site. The extra slot
 * collects malformed opcodes without using them as array indexes. */
enum { VENUS_OPCODE_COUNT = 346, VENUS_TOP = 8 };
enum venus_stage {
    VENUS_QUEUE_SUBMIT, VENUS_FENCE_WAIT, VENUS_TIMELINE_WAIT, VENUS_DEVICE_IDLE,
    VENUS_ALLOC, VENUS_EXPORT, VENUS_IOCTL, VENUS_MMAP, VENUS_SHMEM, VENUS_STAGE_COUNT,
};
struct venus_span { uint64_t ticks, max; uint32_t count; };
struct venus_slow_cmd { uint64_t ticks, end; uint32_t seqno, bytes; unsigned op; };
/* Timing of one batch in this many on a ring with a steady stream of them (the main ring: tens of thousands a second); the rings that batch rarely are timed in full. */
#define VENUS_DEFAULT_OPCODE_EVERY 256
enum venus_cost_phase {
    VENUS_DESCRIPTOR_ALLOC_TOTAL, VENUS_DESCRIPTOR_WRAPPERS, VENUS_DESCRIPTOR_ALLOC_NATIVE,
    VENUS_DESCRIPTOR_PUBLISH, VENUS_DESCRIPTOR_RESET_TOTAL, VENUS_DESCRIPTOR_RESET_NATIVE,
    VENUS_DESCRIPTOR_UNPUBLISH, VENUS_DESCRIPTOR_UPDATE_TOTAL, VENUS_DESCRIPTOR_UPDATE_NATIVE,
    VENUS_COST_COUNT,
};
struct venus_cost { struct venus_span wall, cpu; };
struct venus_cost_stamp { uint64_t wall, cpu; };
enum { VENUS_CPU_SLOTS = 32 };
struct venus_cpu_stat { uint64_t batches, ticks, bytes; };
/* The main Venus ring's per-batch work.  PS5WL_VENUS_LAZY_HEAD=0 at gpud start turns lazy head publication off (vkr 0167, on by default): a batch that ends with nothing to show
 * leaves the ring head unpublished until a publication point or the ring idles (see vkr_ring.c).  PS5WL_VENUS_RING_INPLACE=1 turns decoding in place on (vkr 0168, off by
 * default): a batch that does not wrap is decoded from the guest's ring, not copied out first (on a host with the guest on another core it measured no faster than the copy). */
enum { VENUS_RING_NO_LAZY_HEAD = 1, VENUS_RING_INPLACE = 2 };
extern unsigned venus_ring_opts;
/* Pipeline creation beside the main ring (vkr_pipeline_jobs.h, vkr 0170): the worker count, 0 = off.  PS5WL_VENUS_PIPELINE_JOBS=0 is the kill switch, PS5WL_VENUS_PIPELINE_WORKERS=n sets
 * the count (default 3, at most 8); read once per context. */
unsigned venus_pipeline_workers(void);
/* The jobs' counters since the context's main ring started (the log line is `gpud venus pjobs`). */
struct venus_pjob_stats {
    uint64_t jobs, bytes, run_ns, run_max_ns, queue_ns, queue_max_ns;
    uint64_t touch_waits, touch_ns, touch_max_ns;
    uint64_t destroy_waits, destroy_ns, destroy_max_ns;
    uint64_t all_waits, all_ns;
    uint64_t full_waits, inline_commands, inline_reply, deferred;
    uint32_t max_queued, failed;
};
void venus_pjobs_report(uint32_t ctx, uint64_t ring, unsigned workers, const struct venus_pjob_stats *stats);
/* The PC sampler's op slot (venus_metrics.pc_op) holds the type of the command being dispatched, and this between commands: the ring thread copies the batch out of
 * the guest's ring before the first command and publishes the head after each, and a sample taken there used to carry the command before it (vkCreateInstance is
 * type 0, so 0 would not do).  In the BL4 profile that put the batch copy and the head publish (33 % of the samples "in" vkUpdateDescriptorSets) under that command. */
#define VENUS_PC_OP_BETWEEN UINT32_MAX
struct venus_metrics {
    uint64_t ring_id, start_ns, start_tick, start_cpu, start_block, start_switch;
    uint64_t start_user_us, start_sys_us, start_minflt, start_majflt;   /* RUSAGE_THREAD at the window's start: the thread's user / system CPU and its page faults */
    uint32_t ctx_id, capacity, seqno, pending_bytes;
    bool cpu_valid, sched_valid, sample_batch;
    _Atomic bool *pc_in_batch;
    _Atomic uint32_t *pc_op; /* the PC sampler's slot for the command being dispatched (venus_pc_profile.h); NULL when this ring is not sampled */
    struct venus_span op[2][VENUS_OPCODE_COUNT + 1], stage[VENUS_STAGE_COUNT];
    struct venus_cost cost[VENUS_COST_COUNT];
    struct venus_slow_cmd slow[2][VENUS_TOP];
    struct venus_span batch, notify;
    uint64_t bytes, top, nested;
    uint32_t max_bytes, max_commands, near_full, command_count;
    unsigned opcode_every, batch_sequence, sampled_batches;
    struct venus_cpu_stat cpu[VENUS_CPU_SLOTS];
    struct venus_place_tally place; /* where the batches ended: reset each window, last_plus1 kept */
    /* The commands the ring thread ran inline that are not descriptor traffic, timed one by one (venus_inline_note): what the ring was away from the guest for, per window. */
    uint64_t inl_count, inl_ticks, inl_max, inl_over, inl_over_ticks, inl_slow_ticks;
    uint32_t inl_max_op;
    /* The commands of the window that wrote a reply (the guest waits for each: a wait is a yield syscall per ~6 us on the console, Mesa vn_relax); counted at the dispatch by vkr_ring.c. */
    uint64_t replies;
};
extern _Thread_local struct venus_metrics *venus_ring_metrics;

/* One command of the ring thread that took `elapsed` ticks; the window's longest, its type, and how many took 1 ms or more are kept. */
static inline void venus_inline_note(struct venus_metrics *m, uint32_t op, uint64_t elapsed)
{
    m->inl_count++;
    m->inl_ticks += elapsed;
    if (elapsed > m->inl_max) {
        m->inl_max = elapsed;
        m->inl_max_op = op;
    }
    if (m->inl_slow_ticks && elapsed >= m->inl_slow_ticks) {
        m->inl_over++;
        m->inl_over_ticks += elapsed;
    }
}

uint64_t venus_mono_ns(void);
/* The span of ns nanoseconds in venus_tick() units (calibrates on first use). */
uint64_t venus_ns_to_ticks(uint64_t ns);
uint64_t venus_thread_cpu_ns(void);
void venus_profile_start(void);
void venus_profile_stop(void);
/* FN1: ring totals folded in at every window flush (15 s), so a reading lags by up to one window. near_full counts commands of at least 3/4 of
 * the ring's size; max_cmd_bytes is the largest single command seen; batches counts timed batches. */
struct venus_fe_ring { uint64_t near_full, batches; uint32_t max_cmd_bytes; };
void venus_fe_ring_stats(struct venus_fe_ring *out);
void venus_log_sched(const char *role, uint32_t ctx, uint64_t ring, uint32_t capacity);
void venus_metrics_drain(void);

static inline uint64_t venus_tick(void)
{
#if defined(__x86_64__)
    /* Ordered against the measured work; no syscall on the command path. */
    __asm__ volatile("lfence" ::: "memory");
    return __builtin_ia32_rdtsc();
#else
    return venus_mono_ns();
#endif
}

/* venus_tick() and the number the kernel gives the CPU it ran on (rdtscp's IA32_TSC_AUX; 0 where there is none): the same ordering, one
 * instruction, no syscall. */
static inline uint64_t venus_tick_cpu(unsigned *cpu)
{
#if defined(__x86_64__)
    unsigned lo, hi, aux;
    __asm__ volatile("rdtscp" : "=a"(lo), "=d"(hi), "=c"(aux) : : "memory");
    __asm__ volatile("lfence" ::: "memory");
    *cpu = aux & 0xfff;
    return ((uint64_t)hi << 32) | lo;
#else
    *cpu = 0;
    return venus_mono_ns();
#endif
}

/* A batch that ended on CPU cpu: where the ring thread spends its time and how fast it is there (ticks per KiB by CPU show a slow SMT
 * sibling or a migration a capture could not see before). Slot VENUS_CPU_SLOTS - 1 also takes every CPU number past it. */
static inline void venus_cpu_note(struct venus_metrics *m, unsigned cpu, uint64_t ticks, uint32_t bytes)
{
    if (!PS5WL_PROFILING) return;
    struct venus_cpu_stat *s = &m->cpu[cpu < VENUS_CPU_SLOTS ? cpu : VENUS_CPU_SLOTS - 1];
    s->batches++;
    s->ticks += ticks;
    s->bytes += bytes;
    venus_place_tally_note(&m->place, cpu); /* migrations and CCX residency of the ring thread (venus_place.h) */
}

static inline void venus_span_add(struct venus_span *span, uint64_t elapsed)
{
    if (!PS5WL_PROFILING) return;
    span->count++;
    span->ticks += elapsed;
    if (elapsed > span->max) span->max = elapsed;
}

static inline struct venus_metrics *venus_sampled_ring(void)
{
    struct venus_metrics *m = venus_ring_metrics;
    return m && m->sample_batch ? m : NULL;
}

/* The wall time of a descriptor phase is two venus_tick() reads.  Its thread CPU time is a clock_gettime(CLOCK_THREAD_CPUTIME_ID) system call at each end.  A
 * sampled batch of the BL4 main ring showed vkUpdateDescriptorSets at 2.2 us a call, 126 ns of it the native call, so those system calls inflated what the
 * always-on timing measures: the CPU time is read only when PS5WL_VENUS_COST_CPU=1 (venus_cost_cpu), and the phases' cpu_count is 0 in the log otherwise. */
extern bool venus_cost_cpu;

static inline struct venus_cost_stamp venus_cost_begin(const struct venus_metrics *m)
{
    if (!m) return (struct venus_cost_stamp){0};
    const uint64_t cpu = venus_cost_cpu ? venus_thread_cpu_ns() : 0;
    return (struct venus_cost_stamp){venus_tick(), cpu};
}

static inline void venus_cost_end(struct venus_metrics *m, enum venus_cost_phase phase,
                                  struct venus_cost_stamp begin)
{
    if (!m) return;
    const uint64_t wall = venus_tick();
    venus_span_add(&m->cost[phase].wall, wall - begin.wall);
    if (begin.cpu) {
        const uint64_t cpu = venus_thread_cpu_ns();
        if (cpu >= begin.cpu) venus_span_add(&m->cost[phase].cpu, cpu - begin.cpu);
    }
}

/* Record inclusive call time (may itself execute, wait or be descheduled).
 * Active only in a selected diagnostic batch or for blob export. */
extern _Thread_local struct venus_span *venus_stage_metrics;
#define VENUS_TIME(stage, call) __extension__ ({ \
    struct venus_span *const venus_record_ = venus_stage_metrics; \
    const uint64_t venus_start_ = venus_record_ ? venus_tick() : 0; \
    __auto_type venus_result_ = (call); \
    if (venus_record_) venus_span_add(&venus_record_[(stage)], venus_tick() - venus_start_); \
    venus_result_; \
})

/* Ordering is unchanged: top command ends when its existing head store is
 * reached. Nested command times are inclusive and must not be added to top. */
void venus_command_end(struct venus_metrics *m, bool nested, unsigned op, uint64_t start, uint64_t end);
void venus_metrics_start(struct venus_metrics *m);
void venus_metrics_flush(struct venus_metrics *m, uint64_t now_ns, bool final);

/* Per context, two adjacent layers of RESOURCE_CREATE_BLOB; renderer times
 * are a subset of the core receive span, and stage times of renderer create. */
enum venus_blob_layer { VENUS_BLOB_CORE, VENUS_BLOB_RENDERER };
enum venus_blob_phase { VENUS_BLOB_LOCK, VENUS_BLOB_PREP, VENUS_BLOB_CREATE_OR_SEND,
                        VENUS_BLOB_RECV_OR_REPLY, VENUS_BLOB_REGISTER, VENUS_BLOB_PHASE_COUNT };
void venus_blob_record(enum venus_blob_layer layer, uint32_t ctx, uint32_t res,
                       uint64_t bytes, bool ok, uint64_t begin, uint64_t end,
                       const uint64_t phases[VENUS_BLOB_PHASE_COUNT],
                       const struct venus_span *stages);
void venus_blob_flush(enum venus_blob_layer layer, uint32_t ctx);
#endif
