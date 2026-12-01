/* One opt-in native capture. Hot scopes never open or write a file. */
#include "gpu_timeline.h"

#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>
#include <zlib.h>

#include "ps5log.h"

#define NAME_SIZE 64
#define EVENT_CAP (1u << 18)
#define SECOND UINT64_C(1000000000)
#define RUN_DELAY (60 * SECOND)
#define RUN_TIME (6 * SECOND)
#define ARTIFACT_LIMIT (64u * 1024u * 1024u)
#define ARTIFACT_CHUNK 224u

struct event {
    uint64_t start, end, tid;
    unsigned ctx, arg;
    char kind;
    char name[NAME_SIZE];
};

static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
static atomic_bool active;
static struct event *events;
static unsigned used, dropped;
static int cpu_fd = -1;
static uint64_t start_ns, stop_ns, clock_lo, clock_gpu_ns, clock_hi;
static char cpu_path[sizeof(PS5WL_DATA_ROOT "/captures/timeline-9999999999-99999.cpu") + 16];
static char gpu_path[sizeof(cpu_path)];
static char artifact_id[48];
static struct {
    z_stream stream;
    uint64_t left;
    uLong crc;
    unsigned index, seq;
    int fd;
    unsigned char input[8192];
} artifact = { .fd = -1 };

static void artifact_close(void);

static uint64_t now_ns(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * SECOND + ts.tv_nsec;
}

void ps5wl_gpu_timeline_prepare(void)
{
    const uint64_t start = now_ns() + RUN_DELAY;
    char range[64];
    (void)mkdir(PS5WL_DATA_ROOT "/captures", 0700);
    long long epoch = (long long)time(NULL);
    snprintf(cpu_path, sizeof(cpu_path), PS5WL_DATA_ROOT "/captures/timeline-%lld-%d.cpu", epoch, getpid());
    snprintf(artifact_id, sizeof(artifact_id), "%lld.%d", epoch, getpid());
    snprintf(gpu_path, sizeof(gpu_path), PS5WL_DATA_ROOT "/captures/timeline-%lld-%d.gpu.json", epoch, getpid());
    snprintf(range, sizeof(range), "%" PRIu64 ":%" PRIu64, start, start + RUN_TIME);
    cpu_fd = open(cpu_path, O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0600);
    if (cpu_fd < 0) {
        ps5log("gpu timeline: cannot open %s: %s", cpu_path, strerror(errno));
        return;
    }
    events = malloc(EVENT_CAP * sizeof(*events));
    if (!events || setenv("MESA_GPU_TRACEFILE", gpu_path, 1) ||
        setenv("MESA_GPU_TRACES", "print_json", 1) ||
        setenv("PS5WL_RADV_TRACE_RANGE_NS", range, 1)) {
        ps5log("gpu timeline: cannot arm capture: %s", strerror(errno));
        free(events);
        events = NULL;
        close(cpu_fd);
        unlink(cpu_path);
        cpu_fd = -1;
        return;
    }
    start_ns = start;
    stop_ns = start + RUN_TIME;
    ps5log("gpu timeline: armed; start in 60s for 6s, cpu=%s gpu=%s deadline_ns=%" PRIu64,
           cpu_path, gpu_path, stop_ns);
}

uint64_t ps5wl_gpu_timeline_begin(void)
{
    return atomic_load_explicit(&active, memory_order_relaxed) ? __builtin_ia32_rdtsc() : 0;
}

static struct event *append_locked(char kind, const char *name, unsigned ctx, unsigned arg, uint64_t start, uint64_t end)
{
    if (used == EVENT_CAP) {
        dropped++;
        return NULL;
    }
    struct event *e = &events[used++];
    e->start = start;
    e->end = end;
    e->tid = (uintptr_t)pthread_self();
    e->ctx = ctx;
    e->arg = arg;
    e->kind = kind;
    unsigned i = 0;
    for (; i + 1 < sizeof(e->name) && name[i]; i++)
        e->name[i] = (unsigned char)name[i] < ' ' ? ' ' : name[i];
    e->name[i] = '\0';
    return e;
}

void *ps5wl_gpu_timeline_scope_begin(const char *name)
{
    const uint64_t start = ps5wl_gpu_timeline_begin();
    if (!start)
        return NULL;
    pthread_mutex_lock(&lock);
    struct event *e = atomic_load_explicit(&active, memory_order_relaxed) ?
                      append_locked('R', name, 0, 0, start, 0) : NULL;
    pthread_mutex_unlock(&lock);
    return e;
}

void ps5wl_gpu_timeline_scope_end(void *scope)
{
    const uint64_t end = ps5wl_gpu_timeline_begin();
    if (!scope || !end)
        return;
    pthread_mutex_lock(&lock);
    if (atomic_load_explicit(&active, memory_order_relaxed))
        ((struct event *)scope)->end = end;
    pthread_mutex_unlock(&lock);
}
void ps5wl_gpu_timeline_record(char kind, const char *name, unsigned ctx, unsigned arg, uint64_t start, uint64_t end)
{
    if (!start || end < start || !atomic_load_explicit(&active, memory_order_relaxed))
        return;
    pthread_mutex_lock(&lock);
    if (atomic_load_explicit(&active, memory_order_relaxed))
        append_locked(kind, name, ctx, arg, start, end);
    pthread_mutex_unlock(&lock);
}

void ps5wl_gpu_timeline_gl_end(uint64_t start, const char *name)
{
    if (start)
        ps5wl_gpu_timeline_record('G', name, 0, 0, start, __builtin_ia32_rdtsc());
}

void ps5wl_gpu_timeline_vk_end(uint64_t start, const char *name)
{
    ps5wl_gpu_timeline_record('A', name, 0, 0, start, __builtin_ia32_rdtsc());
}

void ps5wl_gpu_timeline_finish(void)
{
    if (cpu_fd < 0) {
        if (artifact.fd >= 0)
            artifact_close();
        return;
    }
    pthread_mutex_lock(&lock);
    atomic_store_explicit(&active, false, memory_order_relaxed);
    pthread_mutex_unlock(&lock);
    FILE *out = fdopen(cpu_fd, "w");
    if (out) {
        fprintf(out, "P5TL1\t%" PRIu64 "\t%" PRIu64 "\t%" PRIu64 "\t%u\t%u\n",
                clock_lo, clock_gpu_ns, clock_hi, used, dropped);
        for (unsigned i = 0; i < used; i++) {
            const struct event *e = &events[i];
            if (fprintf(out, "%" PRIu64 "\t%" PRIu64 "\t%" PRIu64 "\t%c\t%u\t%u\t%s\n",
                        e->start, e->end, e->tid, e->kind, e->ctx, e->arg, e->name) < 0)
                break;
        }
        if (fclose(out))
            ps5log("gpu timeline: CPU trace write failed: %s", strerror(errno));
    } else {
        ps5log("gpu timeline: fdopen failed: %s", strerror(errno));
        close(cpu_fd);
    }
    free(events);
    events = NULL;
    cpu_fd = -1;
    ps5log("gpu timeline: CPU file closed events=%u dropped=%u calibration_gpu_ns=%" PRIu64,
           used, dropped, clock_gpu_ns);
}

static const char *artifact_kind(void)
{
    return artifact.index == 0 ? "cpu" : "gpu";
}

static void artifact_close(void)
{
    deflateEnd(&artifact.stream);
    close(artifact.fd);
    artifact.fd = -1;
    artifact.index++;
}

/* Retransmit compressed captures using the existing collector; never read
 * from a renderer thread, open an extra listener, or fill the 256-line ring
 * in one go. The receiver verifies the raw length and CRC, not log timing. */
static void artifact_tick(void)
{
    if (artifact.index >= 2)
        return;
    if (artifact.fd < 0) {
        const char *path = artifact.index == 0 ? cpu_path : gpu_path;
        int fd = open(path, O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
        struct stat st;
        if (fd < 0 || fstat(fd, &st) || !S_ISREG(st.st_mode) ||
            st.st_size <= 0 || st.st_size > (off_t)ARTIFACT_LIMIT) {
            ps5log("gpu timeline artifact id=%s kind=%s error=unavailable", artifact_id, artifact_kind());
            if (fd >= 0)
                close(fd);
            artifact.index++;
            return;
        }
        memset(&artifact.stream, 0, sizeof(artifact.stream));
        if (deflateInit(&artifact.stream, Z_BEST_SPEED) != Z_OK) {
            ps5log("gpu timeline artifact id=%s kind=%s error=compress-init", artifact_id, artifact_kind());
            close(fd);
            artifact.index++;
            return;
        }
        artifact.fd = fd;
        artifact.left = (uint64_t)st.st_size;
        artifact.crc = crc32(0, Z_NULL, 0);
        artifact.seq = 0;
        ps5log("gpu timeline artifact id=%s kind=%s begin bytes=%" PRIu64,
               artifact_id, artifact_kind(), artifact.left);
    }

    static const char hex[] = "0123456789abcdef";
    for (unsigned work = 0; work < 24; work++) {
        if (!artifact.stream.avail_in && artifact.left) {
            size_t need = artifact.left < sizeof(artifact.input) ? (size_t)artifact.left : sizeof(artifact.input);
            ssize_t count = read(artifact.fd, artifact.input, need);
            if (count < 0 && errno == EINTR)
                return;
            if (count <= 0)
                goto fail;
            artifact.left -= (uint64_t)count;
            artifact.crc = crc32(artifact.crc, artifact.input, (uInt)count);
            artifact.stream.next_in = artifact.input;
            artifact.stream.avail_in = (uInt)count;
        }

        unsigned char data[ARTIFACT_CHUNK];
        artifact.stream.next_out = data;
        artifact.stream.avail_out = sizeof(data);
        int rc = deflate(&artifact.stream, artifact.left ? Z_NO_FLUSH : Z_FINISH);
        if (rc != Z_OK && rc != Z_STREAM_END)
            goto fail;
        unsigned len = sizeof(data) - artifact.stream.avail_out;
        if (len) {
            char encoded[ARTIFACT_CHUNK * 2 + 1];
            for (unsigned i = 0; i < len; i++) {
                encoded[2 * i] = hex[data[i] >> 4];
                encoded[2 * i + 1] = hex[data[i] & 15];
            }
            encoded[2 * len] = '\0';
            ps5log("gpu timeline artifact id=%s kind=%s chunk seq=%u data=%s",
                   artifact_id, artifact_kind(), artifact.seq++, encoded);
        }
        if (rc == Z_STREAM_END) {
            ps5log("gpu timeline artifact id=%s kind=%s end chunks=%u crc32=%08lx",
                   artifact_id, artifact_kind(), artifact.seq, artifact.crc);
            artifact_close();
            return;
        }
    }
    return;
fail:
    ps5log("gpu timeline artifact id=%s kind=%s error=interrupted", artifact_id, artifact_kind());
    artifact_close();
}

void ps5wl_gpu_timeline_tick(void)
{
    const uint64_t now = now_ns();
    if (cpu_fd < 0) {
        if (stop_ns && now >= stop_ns + 2 * SECOND)
            artifact_tick();
        return;
    }
    if (now >= stop_ns) {
        ps5wl_gpu_timeline_finish();
    } else if (now >= start_ns && !atomic_load_explicit(&active, memory_order_relaxed)) {
        uint64_t (*gpu_time_ns)(void) = dlsym(RTLD_DEFAULT, "ps5wl_radv_trace_clock_ns");
        if (gpu_time_ns) {
            clock_lo = __builtin_ia32_rdtsc();
            clock_gpu_ns = gpu_time_ns();
            clock_hi = __builtin_ia32_rdtsc();
        }
        atomic_store_explicit(&active, true, memory_order_relaxed);
        ps5log("gpu timeline: capturing; invoke Overview now tsc=%" PRIu64,
               (uint64_t)__builtin_ia32_rdtsc());
    }
}
