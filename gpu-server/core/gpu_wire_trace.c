#define _GNU_SOURCE
#include "ps5wl_gpu_trace_writer.h"
#include <errno.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#define TRACE_QUEUE_SLOTS 72u /* One complete 64 MiB STAGING_PUSH plus framing and concurrent control. */
struct trace_entry {
    struct ps5wl_gpu_trace_record record;
    unsigned char bytes[];
};
struct ps5wl_gpu_trace_writer {
    pthread_mutex_t lock;
    pthread_cond_t ready;
    pthread_t thread;
    struct trace_entry *queue[TRACE_QUEUE_SLOTS];
    unsigned read_index, used;
    uint64_t sequence, scheduled_bytes, file_limit;
    uint64_t failed_object, failed_bytes;
    struct ps5wl_gpu_trace_file header;
    int fd;
    bool finishing, incomplete;
    const char *reason;
    ps5wl_gpu_trace_notice notice;
    void *opaque;
};

/* The vkr hook cannot infer a socket from a Vulkan context ID. */
static pthread_mutex_t venus_contexts_lock = PTHREAD_MUTEX_INITIALIZER;
static _Atomic(struct ps5wl_gpu_trace_writer *) active_writer;
static struct {
    uint32_t context;
    uint64_t connection;
} venus_contexts[64];
static uint64_t trace_clock(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}

static bool trace_hash(const char *text, uint8_t result[32])
{
    if (!text || strlen(text) != 64) return false;
    unsigned nonzero = 0;
    for (unsigned i = 0; i < 32; i++) {
        unsigned value = 0;
        for (unsigned j = 0; j < 2; j++) {
            char digit = text[2 * i + j];
            unsigned nibble = digit >= '0' && digit <= '9' ? (unsigned)(digit - '0') :
                              digit >= 'a' && digit <= 'f' ? (unsigned)(digit - 'a' + 10) :
                              digit >= 'A' && digit <= 'F' ? (unsigned)(digit - 'A' + 10) : 256;
            if (nibble > 15) return false;
            value = value * 16 + nibble;
        }
        result[i] = (uint8_t)value;
        nonzero |= value;
    }
    return nonzero != 0;
}

static bool trace_write(int fd, const void *data, size_t bytes)
{
    const unsigned char *p = data;
    while (bytes) {
        ssize_t n = write(fd, p, bytes);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) return false;
        p += n;
        bytes -= (size_t)n;
    }
    return true;
}

static void trace_poison(struct ps5wl_gpu_trace_writer *w, const char *reason)
{
    if (!w->incomplete) {
        w->reason = reason;
        w->incomplete = true;
    }
    pthread_cond_signal(&w->ready);
}

void ps5wl_gpu_trace_incomplete(struct ps5wl_gpu_trace_writer *w, const char *reason)
{
    if (!w) return;
    pthread_mutex_lock(&w->lock);
    trace_poison(w, reason ? reason : "capture incomplete");
    pthread_mutex_unlock(&w->lock);
}
void ps5wl_gpu_trace_incomplete_detail(struct ps5wl_gpu_trace_writer *w,
                                       const char *reason, uint64_t object,
                                       uint64_t bytes)
{
    if (!w) return;
    pthread_mutex_lock(&w->lock);
    if (!w->incomplete) {
        w->failed_object = object;
        w->failed_bytes = bytes;
        trace_poison(w, reason ? reason : "capture incomplete");
    }
    pthread_mutex_unlock(&w->lock);
}


static bool trace_terminal(struct ps5wl_gpu_trace_writer *w, uint32_t kind)
{
    struct ps5wl_gpu_trace_record terminal = {
        .sequence = ++w->sequence, .monotonic_ns = trace_clock(), .kind = kind,
        .object = kind == PS5WL_GPU_TRACE_INCOMPLETE ? w->failed_object : 0,
        .offset = kind == PS5WL_GPU_TRACE_INCOMPLETE ? w->failed_bytes : 0,
    };
    return trace_write(w->fd, &terminal, sizeof(terminal));
}

static void *trace_worker(void *arg)
{
    struct ps5wl_gpu_trace_writer *w = arg;
    bool disk_ok = trace_write(w->fd, &w->header, sizeof(w->header));
    if (!disk_ok) ps5wl_gpu_trace_incomplete(w, "header write failed");
    if (disk_ok && w->notice) w->notice(w->opaque, "gpu wire capture started");
    for (;;) {
        pthread_mutex_lock(&w->lock);
        while (!w->used && !w->finishing)
            pthread_cond_wait(&w->ready, &w->lock);
        if (!w->used && w->finishing) {
            bool incomplete = w->incomplete || !disk_ok;
            const char *reason = w->reason;
            pthread_mutex_unlock(&w->lock);
            if (disk_ok && fsync(w->fd)) {
                incomplete = true;
                reason = "gpu wire capture flush failed";
            }
            if (disk_ok) {
                off_t end = lseek(w->fd, 0, SEEK_CUR);
                uint32_t kind = incomplete ? PS5WL_GPU_TRACE_INCOMPLETE : PS5WL_GPU_TRACE_END;
                bool terminal_ok = trace_terminal(w, kind);
                if (terminal_ok && fsync(w->fd)) {
                    /* Never leave an END after a failed terminal sync. */
                    if (kind == PS5WL_GPU_TRACE_END && end >= 0)
                        (void)ftruncate(w->fd, end);
                    terminal_ok = false;
                }
                if (!terminal_ok) {
                    incomplete = true;
                    reason = "gpu wire capture terminal write/flush failed";
                }
            }
            if (w->notice) {
                if (incomplete && w->failed_object) {
                    char message[256];
                    snprintf(message, sizeof(message),
                             "%s resource=%llu bytes=%llu",
                             reason ? reason : "gpu wire capture incomplete",
                             (unsigned long long)w->failed_object,
                             (unsigned long long)w->failed_bytes);
                    w->notice(w->opaque, message);
                } else {
                    w->notice(w->opaque, incomplete ?
                        (reason ? reason : "gpu wire capture disk failure") : "gpu wire capture complete");
                }
            }
            break;
        }
        struct trace_entry *entry = w->queue[w->read_index];
        w->queue[w->read_index] = NULL;
        w->read_index = (w->read_index + 1) % TRACE_QUEUE_SLOTS;
        w->used--;
        pthread_mutex_unlock(&w->lock);
        if (disk_ok && (!trace_write(w->fd, &entry->record, sizeof(entry->record)) ||
                        !trace_write(w->fd, entry->bytes, entry->record.payload_bytes))) {
            disk_ok = false;
            ps5wl_gpu_trace_incomplete(w, "gpu wire capture write failed");
        }
        free(entry);
    }
    close(w->fd);
    return NULL;
}

struct ps5wl_gpu_trace_writer *ps5wl_gpu_trace_start_fd(
    int fd, uint64_t limit, const char *source, const char *mesa,
    ps5wl_gpu_trace_notice notice, void *opaque)
{
    struct stat st;
    if (fd < 0 || fstat(fd, &st) || !S_ISREG(st.st_mode) || st.st_size ||
        limit < sizeof(struct ps5wl_gpu_trace_file) + 2 * sizeof(struct ps5wl_gpu_trace_record)) {
        errno = EINVAL;
        return NULL;
    }
    struct ps5wl_gpu_trace_writer *w = calloc(1, sizeof(*w));
    if (!w) return NULL;
    if (!trace_hash(source, w->header.gpud_source_sha256) ||
        !trace_hash(mesa, w->header.mesa_dso_sha256)) {
        free(w);
        errno = EINVAL;
        return NULL;
    }
    memcpy(w->header.magic, PS5WL_GPU_TRACE_MAGIC, sizeof(w->header.magic));
    w->header.version = PS5WL_GPU_TRACE_VERSION;
    w->header.header_bytes = sizeof(w->header);
    w->header.started_monotonic_ns = trace_clock();
    w->header.file_limit_bytes = limit;
    w->scheduled_bytes = sizeof(w->header);
    w->file_limit = limit;
    w->fd = fd;
    w->notice = notice;
    w->opaque = opaque;
    bool mutex_ready = false, cond_ready = false;
    int rc = pthread_mutex_init(&w->lock, NULL);
    if (!rc) {
        mutex_ready = true;
        rc = pthread_cond_init(&w->ready, NULL);
    }
    if (!rc) {
        cond_ready = true;
        pthread_mutex_lock(&venus_contexts_lock);
        if (atomic_load_explicit(&active_writer, memory_order_relaxed))
            rc = EBUSY;
        else {
            rc = pthread_create(&w->thread, NULL, trace_worker, w);
            if (!rc) atomic_store_explicit(&active_writer, w, memory_order_release);
        }
        pthread_mutex_unlock(&venus_contexts_lock);
    }
    if (rc) {
        if (cond_ready) pthread_cond_destroy(&w->ready);
        if (mutex_ready) pthread_mutex_destroy(&w->lock);
        free(w);
        errno = rc;
        return NULL;
    }
    return w;
}

void ps5wl_gpu_trace_emit(struct ps5wl_gpu_trace_writer *w,
    uint64_t connection_id, uint32_t kind, uint32_t command, uint32_t flags,
    uint64_t object, uint64_t offset, const void *first, size_t first_bytes,
    const void *second, size_t second_bytes)
{
    if (!w) return;
    if ((first_bytes && !first) || (second_bytes && !second) ||
        SIZE_MAX - first_bytes < second_bytes ||
        ((kind != PS5WL_GPU_TRACE_REQUEST && kind != PS5WL_GPU_TRACE_RESPONSE) &&
         UINT64_MAX - offset < first_bytes + second_bytes)) {
        ps5wl_gpu_trace_incomplete(w, "gpu wire capture invalid payload");
        return;
    }
    if (!connection_id || kind < PS5WL_GPU_TRACE_OPEN ||
        kind > PS5WL_GPU_TRACE_FD_SIGNAL ||
        kind == PS5WL_GPU_TRACE_END || kind == PS5WL_GPU_TRACE_INCOMPLETE ||
        (flags & (PS5WL_GPU_TRACE_CHUNK_BEGIN | PS5WL_GPU_TRACE_CHUNK_END)) ||
        ((kind == PS5WL_GPU_TRACE_OPEN || kind == PS5WL_GPU_TRACE_CLOSE ||
          kind == PS5WL_GPU_TRACE_FD_SIGNAL || kind == PS5WL_GPU_TRACE_TIMING) &&
         first_bytes + second_bytes !=
             (kind == PS5WL_GPU_TRACE_FD_SIGNAL ? 1u :
              kind == PS5WL_GPU_TRACE_TIMING ? 16u : 0u))) {
        ps5wl_gpu_trace_incomplete(w, "gpu wire capture invalid event");
        return;
    }
    size_t remaining = first_bytes + second_bytes;
    const size_t total = remaining;
    const unsigned char *a = first, *b = second;
    size_t a_left = first_bytes;
    pthread_mutex_lock(&w->lock);
    do {
        size_t count = remaining < PS5WL_GPU_TRACE_MAX_CHUNK ? remaining : PS5WL_GPU_TRACE_MAX_CHUNK;
        if (w->incomplete || w->finishing) break;
        if (w->used == TRACE_QUEUE_SLOTS ||
            w->scheduled_bytes > w->file_limit - 2 * sizeof(struct ps5wl_gpu_trace_record) ||
            count + sizeof(struct ps5wl_gpu_trace_record) >
                w->file_limit - 2 * sizeof(struct ps5wl_gpu_trace_record) -
                    w->scheduled_bytes) {
            trace_poison(w, "gpu wire capture queue/file limit exceeded");
            break;
        }
        struct trace_entry *entry = malloc(sizeof(*entry) + count);
        if (!entry) { trace_poison(w, "gpu wire capture queue allocation failed"); break; }
        bool framed = kind == PS5WL_GPU_TRACE_REQUEST || kind == PS5WL_GPU_TRACE_RESPONSE;
        entry->record = (struct ps5wl_gpu_trace_record){
            .sequence = ++w->sequence, .monotonic_ns = trace_clock(),
            .connection_id = connection_id, .kind = kind, .command = command,
            .payload_bytes = (uint32_t)count,
            .flags = flags | (framed && remaining == total ? PS5WL_GPU_TRACE_CHUNK_BEGIN : 0) |
                     (framed && count == remaining ? PS5WL_GPU_TRACE_CHUNK_END : 0),
            .object = framed ? total : object,
            .offset = (framed ? 0 : offset) + total - remaining,
        };
        size_t from_a = a_left < count ? a_left : count;
        if (from_a) { memcpy(entry->bytes, a, from_a); a += from_a; a_left -= from_a; }
        if (count > from_a) { memcpy(entry->bytes + from_a, b, count - from_a); b += count - from_a; }
        w->queue[(w->read_index + w->used) % TRACE_QUEUE_SLOTS] = entry;
        w->used++;
        w->scheduled_bytes += sizeof(entry->record) + count;
        pthread_cond_signal(&w->ready);
        remaining -= count;
    } while (remaining);
    pthread_mutex_unlock(&w->lock);
}

void ps5wl_gpu_trace_bind_venus_context(struct ps5wl_gpu_trace_writer *w,
                                        uint32_t ctx_id, uint64_t connection_id)
{
    if (!w) return;
    pthread_mutex_lock(&venus_contexts_lock);
    unsigned index = 0;
    while (index < 64 && venus_contexts[index].context) index++;
    if (index < 64 && ctx_id && connection_id) {
        venus_contexts[index].context = ctx_id;
        venus_contexts[index].connection = connection_id;
    } else {
        ps5wl_gpu_trace_incomplete(w, "gpu wire capture Venus context mapping unavailable");
    }
    pthread_mutex_unlock(&venus_contexts_lock);
}

void ps5wl_gpu_trace_unbind_venus_context(uint32_t ctx_id)
{
    pthread_mutex_lock(&venus_contexts_lock);
    for (unsigned i = 0; i < 64; i++)
        if (venus_contexts[i].context == ctx_id) {
            venus_contexts[i].context = 0;
            venus_contexts[i].connection = 0;
            break;
        }
    pthread_mutex_unlock(&venus_contexts_lock);
}

int ps5wl_gpu_trace_venus_ring_emit(uint32_t ctx_id, uint32_t ring_id,
                                    uint64_t offset, const void *bytes, size_t len)
{
    if (!atomic_load_explicit(&active_writer, memory_order_relaxed)) return 0;
    pthread_mutex_lock(&venus_contexts_lock);
    struct ps5wl_gpu_trace_writer *w =
        atomic_load_explicit(&active_writer, memory_order_acquire);
    if (!w) { pthread_mutex_unlock(&venus_contexts_lock); return 0; }
    uint64_t connection_id = 0;
    for (unsigned i = 0; i < 64; i++)
        if (venus_contexts[i].context == ctx_id) {
            connection_id = venus_contexts[i].connection;
            break;
        }
    if (!connection_id || (len && !bytes)) {
        ps5wl_gpu_trace_incomplete(w, "gpu wire capture Venus ring bytes/context unavailable");
        pthread_mutex_unlock(&venus_contexts_lock);
        return -ENOTSUP;
    }
    ps5wl_gpu_trace_emit(w, connection_id, PS5WL_GPU_TRACE_VENUS_RING_BYTES,
                         0, PS5WL_GPU_TRACE_TO_GPUD, ring_id, offset,
                         bytes, len, NULL, 0);
    pthread_mutex_lock(&w->lock);
    bool complete = !w->incomplete;
    pthread_mutex_unlock(&w->lock);
    pthread_mutex_unlock(&venus_contexts_lock);
    return complete ? 0 : -ENOSPC;
}

void ps5wl_gpu_trace_finish(struct ps5wl_gpu_trace_writer *w)
{
    if (!w) return;
    pthread_mutex_lock(&venus_contexts_lock);
    if (atomic_load_explicit(&active_writer, memory_order_relaxed) == w) {
        atomic_store_explicit(&active_writer, NULL, memory_order_release);
        memset(venus_contexts, 0, sizeof(venus_contexts));
    }
    pthread_mutex_unlock(&venus_contexts_lock);
    pthread_mutex_lock(&w->lock);
    w->finishing = true;
    pthread_cond_signal(&w->ready);
    pthread_mutex_unlock(&w->lock);
    pthread_join(w->thread, NULL);
    pthread_cond_destroy(&w->ready);
    pthread_mutex_destroy(&w->lock);
    free(w);
}
