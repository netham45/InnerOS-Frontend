/* Native gpud diagnostic wire capture/replay. Never sent to the Linux guest. */
#ifndef PS5WL_GPU_TRACE_H
#define PS5WL_GPU_TRACE_H

#include <stdint.h>

#define PS5WL_GPU_TRACE_MAGIC "P5GTRC1"
#define PS5WL_GPU_TRACE_VERSION 1u
#define PS5WL_GPU_TRACE_MAX_CHUNK (1u << 20)

enum ps5wl_gpu_trace_kind {
    PS5WL_GPU_TRACE_OPEN = 1,
    PS5WL_GPU_TRACE_REQUEST,
    PS5WL_GPU_TRACE_RESPONSE,
    PS5WL_GPU_TRACE_FD_BYTES,
    PS5WL_GPU_TRACE_BACKING_BYTES,
    PS5WL_GPU_TRACE_VENUS_RING_BYTES,
    PS5WL_GPU_TRACE_CLOSE,
    PS5WL_GPU_TRACE_END,
    PS5WL_GPU_TRACE_INCOMPLETE,
    PS5WL_GPU_TRACE_TIMING,
    PS5WL_GPU_TRACE_FD_SIGNAL,
};

enum ps5wl_gpu_trace_flags {
    PS5WL_GPU_TRACE_TO_GPUD = 1u,
    PS5WL_GPU_TRACE_TO_CLIENT = 2u,
    PS5WL_GPU_TRACE_CHUNK_BEGIN = 4u,
    PS5WL_GPU_TRACE_CHUNK_END = 8u,
    PS5WL_GPU_TRACE_FD_SYNC = 16u,
};

/* All fields are native little endian. Hashes identify the exact source
 * receipt and Mesa RADV DSO; zero hashes are forbidden for a replayable file.
 * The writer produces an END record only after every queued byte is flushed. */
struct ps5wl_gpu_trace_file {
    char magic[8];
    uint32_t version, header_bytes;
    uint64_t started_monotonic_ns, file_limit_bytes;
    uint8_t gpud_source_sha256[32], mesa_dso_sha256[32];
};
_Static_assert(sizeof(struct ps5wl_gpu_trace_file) == 96, "GPU trace header layout");

/* REQUEST/RESPONSE store one vtest framed message, possibly in several
 * consecutive <= MAX_CHUNK records with identical kind/connection/command:
 * object = complete message byte count, offset = byte offset of this chunk,
 * BEGIN/END mark the first/last chunks (both on a single-chunk message).
 * A chunk that is missing, overlaps, changes metadata, or exceeds the
 * advertised complete message invalidates the entire file. There must be
 * no other record in the middle of one message's chunks; otherwise replay
 * refuses the file rather than guessing which stream it belongs to.
 *
 * OPEN is empty at socket accept; the subsequent CREATE_RENDERER REQUEST
 * supplies the NUL-terminated client name. FD_BYTES/BACKING_BYTES/RING_BYTES
 * carry the exact offset-addressed bytes from the receiver's read boundary.
 * For those kinds, object = resource/ring ID and offset = resource
 * byte offset, not a message chunk offset. A zero-byte FD_BYTES event with
 * FD_SYNC denotes the real sync-pipe descriptor handed to the client; its
 * subsequent one-byte write is recorded as FD_SIGNAL. Native replay gets
 * its own real descriptor from gpud and observes its real fence completion,
 * never fabricates a signal. TIMING has a 16-byte payload
 * {uint64_t wall_ns, uint64_t worker_thread_cpu_ns} for one completed native
 * vtest command, never a client-visible response. All events have one
 * globally ordered sequence. Missing bytes, queue overflow, malformed
 * records or absent END make the capture ineligible for replay. */
struct ps5wl_gpu_trace_record {
    uint64_t sequence, monotonic_ns, connection_id;
    uint32_t kind, command, payload_bytes, flags;
    uint64_t object, offset;
};
_Static_assert(sizeof(struct ps5wl_gpu_trace_record) == 56, "GPU trace record layout");

#endif
