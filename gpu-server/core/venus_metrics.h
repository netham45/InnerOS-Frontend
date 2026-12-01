#ifndef PS5WL_VENUS_METRICS_H
#define PS5WL_VENUS_METRICS_H

#include <stdint.h>
#include <stdbool.h>

#define VENUS_INTERVAL_NS UINT64_C(15000000000)

/* Matches vn_dispatch_table, checked at its ring call site. The extra slot
 * collects malformed opcodes without using them as array indexes. */
enum { VENUS_OPCODE_COUNT = 331, VENUS_TOP = 8 };
enum venus_stage {
    VENUS_CTX_OBJECT, VENUS_CTX_RESOURCE, VENUS_CTX_RING, VENUS_CTX_SEQNO,
    VENUS_DEVICE_OBJECT, VENUS_REPLY_LOCK, VENUS_DECODE_LOCK, VENUS_QUEUE_LOCK,
    VENUS_RING_LOCK, VENUS_RING_IDLE, VENUS_RELAX, VENUS_QUEUE_SUBMIT,
    VENUS_FENCE_WAIT, VENUS_TIMELINE_WAIT, VENUS_DEVICE_IDLE,
    VENUS_ALLOC, VENUS_EXPORT, VENUS_IOCTL, VENUS_MMAP, VENUS_SHMEM, VENUS_STAGE_COUNT,
};
struct venus_span { uint64_t ticks, max; uint32_t count; };
struct venus_slow_cmd { uint64_t ticks, end; uint32_t seqno, bytes; unsigned op; };
struct venus_metrics {
    uint64_t ring_id, start_ns, start_tick, start_cpu, start_block, start_switch;
    uint32_t ctx_id, capacity, seqno, pending_bytes;
    bool cpu_valid, sched_valid;
    struct venus_span op[2][VENUS_OPCODE_COUNT + 1], stage[VENUS_STAGE_COUNT];
    struct venus_slow_cmd slow[2][VENUS_TOP];
    struct venus_span batch, first_head, copy, poll_bound, notify;
    struct venus_span sampled_busy_wall, sampled_busy_cpu;
    uint64_t bytes, top, nested;
    uint32_t max_bytes, max_commands, near_full, no_pickup_anchor, command_count;
    uint32_t batch_sequence;
};
extern _Thread_local struct venus_metrics *venus_ring_metrics;

uint64_t venus_mono_ns(void);
uint64_t venus_cpu_ns(void);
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

static inline void venus_span_add(struct venus_span *span, uint64_t elapsed)
{
    span->count++;
    span->ticks += elapsed;
    if (elapsed > span->max) span->max = elapsed;
}

/* Record inclusive call time (may itself execute, wait or be descheduled).
 * The scope is active only on a Venus ring consumer or a blob export worker. */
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
