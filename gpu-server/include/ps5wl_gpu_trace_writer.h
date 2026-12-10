#ifndef PS5WL_GPU_TRACE_WRITER_H
#define PS5WL_GPU_TRACE_WRITER_H

#include "ps5wl_gpu_trace.h"
#include <stddef.h>
#include <stdint.h>

struct ps5wl_gpu_trace_writer;
typedef void (*ps5wl_gpu_trace_notice)(void *opaque, const char *message);
/* PS5-native activation (default OFF): PS5WL_GPUD_TRACE_PATH selects the
 * capture name (metadata only, never opened). The limit and source/RADV
 * hashes must also be supplied. A PC collector connects to TCP 7727. */

/* Host-only file fixture; takes ownership of a new regular file on success. */
struct ps5wl_gpu_trace_writer *ps5wl_gpu_trace_start_fd(
    int fd, uint64_t file_limit_bytes, const char *source_sha256,
    const char *mesa_sha256, ps5wl_gpu_trace_notice notice, void *opaque);
/* Native stream: binds the port and accepts one PC connection asynchronously.
 * The stream is the unchanged .p5g binary image; an incomplete capture has
 * no END record, and failure/drop counts are logged through notice. */
struct ps5wl_gpu_trace_writer *ps5wl_gpu_trace_start_tcp(
    uint16_t port, uint64_t file_limit_bytes, const char *source_sha256,
    const char *mesa_sha256, ps5wl_gpu_trace_notice notice, void *opaque);
/* A complete message may be split into offset-addressed, <=1 MiB events.
 * The two vectors are concatenated without allocating a full message copy.
 * The bounded queue holds at most 72 queued <=1 MiB chunks plus one writer
 * in-flight chunk. An enqueue failure permanently poisons the writer; no
 * END will be emitted. */
void ps5wl_gpu_trace_emit(struct ps5wl_gpu_trace_writer *writer,
    uint64_t connection_id, uint32_t kind, uint32_t command, uint32_t flags,
    uint64_t object, uint64_t offset, const void *first, size_t first_bytes,
    const void *second, size_t second_bytes);
void ps5wl_gpu_trace_incomplete(struct ps5wl_gpu_trace_writer *writer,
                                const char *reason);
/* First fatal cause wins. Resource and size are stored on INCOMPLETE. */
void ps5wl_gpu_trace_incomplete_detail(struct ps5wl_gpu_trace_writer *writer,
                                       const char *reason, uint64_t resource,
                                       uint64_t bytes);
/* Call only after all producers/clients have joined. Waits for the dedicated
 * writer and appends END iff all queued events and the terminal record fit. */
void ps5wl_gpu_trace_finish(struct ps5wl_gpu_trace_writer *writer);

/* Called by vkr at the actual ring read boundary, never at submit receipt.
 * An active, unbound context poisons capture instead of inventing ring data.
 * Register/remove context ownership after create / before destroy. */
void ps5wl_gpu_trace_bind_venus_context(struct ps5wl_gpu_trace_writer *writer,
                                        uint32_t ctx_id, uint64_t connection_id);
void ps5wl_gpu_trace_unbind_venus_context(uint32_t ctx_id);
int ps5wl_gpu_trace_venus_ring_emit(uint32_t ctx_id, uint32_t ring_id,
                                    uint64_t offset, const void *bytes, size_t len);
/* Only linked into diagnostic native-replay builds compiled with
 * PS5WL_GPUD_REPLAY_TIMING=1; the ordinary gpud has no observer branch. */
#if defined(PS5WL_GPUD_REPLAY_TIMING) && PS5WL_GPUD_REPLAY_TIMING
typedef void (*ps5wl_gpu_replay_timing_cb)(uint64_t connection_id, uint32_t command,
    uint64_t wall_ns, uint64_t worker_thread_cpu_ns, void *opaque);
void gpud_vtest_set_replay_timing_callback(ps5wl_gpu_replay_timing_cb callback,
                                           void *opaque);
#if defined(PS5WL_GPUD)
/* Native replay writes captured guest CPU backing bytes into the actual
 * attached vrend iov before replaying the next transfer/submit. Not built
 * into the production gpud. The same vrend lock serializes attach/write. */
int gpud_vtest_replay_staging_write(uint32_t resource, uint64_t offset,
                                   const void *bytes, size_t length);
#endif
#endif

/* Opt-in native diagnostic: set PS5WL_GPUD_CTX_CENSUS=1 on gpud startup;
 * call at <=15 s cadence from a diagnostics worker, with a >=32 KiB buffer.
 * Returns -EBUSY if renderer/clients are active, -ENOSPC if truncated.
 * Includes tracked CPU staging bytes; Zink per-context device bytes unknown. */
#if defined(PS5WL_PS5) && defined(PS5WL_GPUD)
int gpud_vtest_virgl_context_census(char *out, size_t capacity);
#endif
#endif
