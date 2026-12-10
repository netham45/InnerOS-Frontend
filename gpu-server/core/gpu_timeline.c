/* One opt-in native capture. Hot scopes only append to bounded RAM. */
#include "gpu_timeline.h"

#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <netinet/in.h>
#include <poll.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <time.h>
#include <unistd.h>

#include "ps5log.h"

#define NAME_SIZE 64
#define EVENT_CAP (1u << 18)
#define SECOND UINT64_C(1000000000)
#define RUN_DELAY (60 * SECOND)
#define RUN_TIME (6 * SECOND)
#define CPU_PORT 7728
#define GPU_PORT 7729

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
static int cpu_listener = -1, gpu_listener = -1, gpu_sink = -1, gpu_write = -1;
static pthread_t gpu_worker;
static uint64_t start_ns, stop_ns, clock_lo, clock_gpu_ns, clock_hi;
static unsigned long long gpu_dropped_bytes;

static int timeline_listener(unsigned port)
{
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) return -1;
    int reuse = 1;
    struct sockaddr_in addr = {
        .sin_family = AF_INET, .sin_port = htons((uint16_t)port),
        .sin_addr.s_addr = htonl(INADDR_ANY),
    };
    if (setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &reuse, sizeof(reuse)) ||
        bind(fd, (struct sockaddr *)&addr, sizeof(addr)) || listen(fd, 1)) {
        int error = errno;
        close(fd);
        errno = error;
        return -1;
    }
    return fd;
}

/* One deadline for the entire CPU artifact, not a fresh timeout per row. */
static bool timeline_send(int fd, const char *data, size_t length, uint64_t deadline_ns)
{
    while (length) {
        struct timespec ts;
        clock_gettime(CLOCK_MONOTONIC, &ts);
        uint64_t now = (uint64_t)ts.tv_sec * SECOND + ts.tv_nsec;
        if (now >= deadline_ns) return false;
        ssize_t n = send(fd, data, length, MSG_DONTWAIT | MSG_NOSIGNAL);
        if (n > 0) {
            data += n;
            length -= (size_t)n;
        } else if (n < 0 && errno == EINTR) {
            continue;
        } else if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
            struct pollfd pfd = { .fd = fd, .events = POLLOUT };
            unsigned wait_ms = (unsigned)((deadline_ns - now + 999999) / 1000000);
            if (poll(&pfd, 1, (int)wait_ms) <= 0) return false;
        } else {
            return false;
        }
    }
    return true;
}

/* Mesa owns the write end of this socketpair. Socket buffers bound RAM while
 * the worker forwards JSON to the PC; a stalled PC times out and the worker
 * drains subsequent bytes with explicit drop counts instead of writing files. */
static void *gpu_stream_worker(void *unused)
{
    (void)unused;
    int pc = -1;
    unsigned char buffer[8192];
    bool broken = false;
    for (;;) {
        ssize_t n = recv(gpu_sink, buffer, sizeof(buffer), 0);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) break;
        if (pc < 0 && !broken) {
            pc = accept(gpu_listener, NULL, NULL);
            if (pc >= 0) {
                struct timeval timeout = { .tv_sec = 2 };
                if (setsockopt(pc, SOL_SOCKET, SO_SNDTIMEO, &timeout, sizeof(timeout))) {
                    ps5log("gpu timeline: GPU collector send timeout setup failed: %s", strerror(errno));
                    close(pc);
                    pc = -1;
                    broken = true;
                }
            } else if (errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR) {
                ps5log("gpu timeline: GPU collector accept failed: %s", strerror(errno));
                broken = true;
            }
        }
        if (pc < 0 || broken) {
            gpu_dropped_bytes += (unsigned long long)n;
            if (!broken)
                ps5log("gpu timeline: GPU collector absent; stream incomplete dropped_bytes=%llu",
                       gpu_dropped_bytes);
            broken = true;
            continue;
        }
        size_t sent = 0;
        while (sent < (size_t)n) {
            ssize_t m = send(pc, buffer + sent, (size_t)n - sent, MSG_NOSIGNAL);
            if (m > 0) { sent += (size_t)m; continue; }
            if (m < 0 && errno == EINTR) continue;
            gpu_dropped_bytes += (size_t)n - sent;
            ps5log("gpu timeline: GPU stream incomplete dropped_bytes=%llu", gpu_dropped_bytes);
            close(pc);
            pc = -1;
            broken = true;
            break;
        }
    }
    if (gpu_dropped_bytes)
        ps5log("gpu timeline: GPU stream incomplete dropped_bytes=%llu", gpu_dropped_bytes);
    if (pc >= 0) close(pc);
    close(gpu_sink);
    close(gpu_listener);
    return NULL;
}

static uint64_t now_ns(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * SECOND + ts.tv_nsec;
}

void ps5wl_gpu_timeline_prepare(void)
{
    const uint64_t start = now_ns() + RUN_DELAY;
    char range[64], sink_fd[32];
    cpu_listener = timeline_listener(CPU_PORT);
    gpu_listener = timeline_listener(GPU_PORT);
    int pair[2];
    if (cpu_listener < 0 || gpu_listener < 0 || socketpair(AF_UNIX, SOCK_STREAM, 0, pair)) {
        ps5log("gpu timeline: cannot open TCP collectors: %s", strerror(errno));
        if (cpu_listener >= 0) close(cpu_listener);
        if (gpu_listener >= 0) close(gpu_listener);
        cpu_listener = gpu_listener = -1;
        return;
    }
    gpu_sink = pair[0];
    int flags = fcntl(gpu_listener, F_GETFL);
    int cpu_flags = fcntl(cpu_listener, F_GETFL);
    if (flags < 0 || cpu_flags < 0 ||
        fcntl(gpu_listener, F_SETFL, flags | O_NONBLOCK) ||
        fcntl(cpu_listener, F_SETFL, cpu_flags | O_NONBLOCK)) {
        ps5log("gpu timeline: collector nonblocking failed: %s", strerror(errno));
        close(pair[0]); close(pair[1]); close(cpu_listener); close(gpu_listener);
        cpu_listener = gpu_listener = gpu_sink = -1;
        return;
    }
    snprintf(sink_fd, sizeof(sink_fd), "%d", pair[1]);
    snprintf(range, sizeof(range), "%" PRIu64 ":%" PRIu64, start, start + RUN_TIME);
    events = malloc(EVENT_CAP * sizeof(*events));
    if (!events || setenv("PS5WL_GPU_TRACE_FD", sink_fd, 1) ||
        setenv("MESA_GPU_TRACES", "print_json", 1) ||
        setenv("PS5WL_RADV_TRACE_RANGE_NS", range, 1)) {
        ps5log("gpu timeline: cannot arm capture: %s", strerror(errno));
        free(events);
        events = NULL;
        close(pair[0]); close(pair[1]); close(cpu_listener); close(gpu_listener);
        cpu_listener = gpu_listener = gpu_sink = -1;
        return;
    }
    int error = pthread_create(&gpu_worker, NULL, gpu_stream_worker, NULL);
    if (error) {
        ps5log("gpu timeline: GPU stream worker failed: %s", strerror(error));
        unsetenv("PS5WL_GPU_TRACE_FD");
        free(events);
        events = NULL;
        close(pair[0]); close(pair[1]); close(cpu_listener); close(gpu_listener);
        cpu_listener = gpu_listener = gpu_sink = -1;
        return;
    }
    gpu_write = pair[1];
    start_ns = start;
    stop_ns = start + RUN_TIME;
    ps5log("gpu timeline: armed; start in 60s for 6s, CPU TCP=%u GPU TCP=%u deadline_ns=%" PRIu64,
           CPU_PORT, GPU_PORT, stop_ns);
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
    if (cpu_listener < 0) return;
    pthread_mutex_lock(&lock);
    atomic_store_explicit(&active, false, memory_order_relaxed);
    pthread_mutex_unlock(&lock);
    int client = accept(cpu_listener, NULL, NULL);
    unsigned emitted = 0;
    bool failed = client < 0;
    const uint64_t deadline_ns = now_ns() + 10 * SECOND;
    if (client >= 0) {
        char line[256];
        int n = snprintf(line, sizeof(line), "P5TL1\t%" PRIu64 "\t%" PRIu64 "\t%" PRIu64 "\t%u\t%u\n",
                         clock_lo, clock_gpu_ns, clock_hi, used, dropped);
        failed = n < 0 || (size_t)n >= sizeof(line) ||
                 !timeline_send(client, line, (size_t)n, deadline_ns);
        for (unsigned i = 0; i < used && !failed; i++) {
            const struct event *e = &events[i];
            n = snprintf(line, sizeof(line), "%" PRIu64 "\t%" PRIu64 "\t%" PRIu64 "\t%c\t%u\t%u\t%s\n",
                         e->start, e->end, e->tid, e->kind, e->ctx, e->arg, e->name);
            failed = n < 0 || (size_t)n >= sizeof(line) ||
                     !timeline_send(client, line, (size_t)n, deadline_ns);
            if (!failed) emitted++;
        }
        close(client);
    }
    close(cpu_listener);
    cpu_listener = -1;
    ps5log("gpu timeline: CPU stream %s events=%u dropped=%u network_dropped=%u calibration_gpu_ns=%" PRIu64,
           failed ? "incomplete" : "complete", used, dropped, used - emitted, clock_gpu_ns);
    free(events);
    events = NULL;
}

void ps5wl_gpu_timeline_shutdown(void)
{
    ps5wl_gpu_timeline_finish();
    if (gpu_write < 0) return;
    void (*mesa_close)(void) = dlsym(RTLD_DEFAULT, "ps5wl_mesa_gpu_trace_close");
    if (mesa_close) mesa_close();
    else ps5log("gpu timeline: Mesa stream close hook unavailable; GPU stream incomplete");
    /* A shared socket shutdown reaches every Mesa duplicate while allowing
     * the reader to drain all already-buffered JSON before EOF. */
    shutdown(gpu_write, SHUT_WR);
    close(gpu_write);
    gpu_write = -1;
    pthread_join(gpu_worker, NULL);
    gpu_sink = gpu_listener = -1;
    unsetenv("PS5WL_GPU_TRACE_FD");
}


void ps5wl_gpu_timeline_tick(void)
{
    const uint64_t now = now_ns();
    if (cpu_listener < 0) return;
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
