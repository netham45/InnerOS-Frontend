/* Native, in-process gpud wire replay. No guest, LKL, or compositor.
 * Meson integration: executable('ps5-wire-replay', 'tests/ps5-wire-replay.c',
 *     dependencies: gpud_dep, install: true).
 * Usage: ps5-wire-replay TRACE VTEST_SOCKET RENDER_SOCKET SOURCE_SHA256 RADV_SHA256
 * The last two arguments are 64-character hexadecimal hashes from the build
 * receipt and loaded RADV DSO; mismatched/unknown provenance is fatal.
 */
#define _GNU_SOURCE
#include "ps5wl_gpud.h"
#include "ps5wl_gpu_trace.h"
#include "ps5wl_gpu_trace_writer.h"
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <pthread.h>
#include <poll.h>
#include <signal.h>
#include <stdbool.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <sys/un.h>
#include <time.h>
#include <ucontext.h>
#include <unistd.h>

#define MAX_CONNECTIONS 64
#define MAX_SAMPLES 4096
#define REPLAY_TIMEOUT_MS 30000
#define CMD_CREATE_RENDERER 8u /* vtest_protocol.h: byte-counted, unlike other requests */
#define CMD_RESOURCE_CREATE_BLOB 18u
#define CMD_RESOURCE_IMPORT 0x100u
#define CMD_CONTEXT_INIT 17u
#define CMD_ATTACH_BACKING 0x104u
#define CMD_DETACH_BACKING 0x105u
#define CMD_STAGING_PUSH 0x106u

struct resource {
    struct resource *next;
    uint32_t id;
    uint64_t size;
    int fd;
    bool backing;
};
struct sync_fd {
    struct sync_fd *next;
    uint64_t slot, capture_ns, replay_ns;
    int fd;
    bool signaled;
};
struct connection {
    uint64_t id;
    int sock, incoming;
    uint32_t ctx, resource, command;
    char name[256];
    uint64_t incoming_end, pending_size, request_started;
    uint64_t partial_done, partial_total, staging_offset;
    uint32_t partial_kind, partial_command, staging_bytes, staging_seen;
    const unsigned char *staging_data;
    struct resource *resources;
    struct sync_fd *syncs;
    bool open, fd_pending, timing_pending;
};
struct replay {
    int trace;
    struct ps5wl_gpu_trace_file file;
    struct connection conn[MAX_CONNECTIONS];
    uint64_t count, bytes, commands;
    const char *socket_path;
    unsigned char *scratch;
    bool profile_enabled;
};
static _Atomic unsigned samples;
static _Atomic unsigned invalid_pcs;
static _Atomic uintptr_t pcs[MAX_SAMPLES];
_Static_assert(ATOMIC_INT_LOCK_FREE == 2 && ATOMIC_POINTER_LOCK_FREE == 2,
               "SIGPROF histogram requires lock-free atomics");

static void sample_pc(int sig, siginfo_t *info, void *context)
{
    (void)sig; (void)info;
    uintptr_t pc = 0;
#if defined(PS5WL_PS5)
    /* PS5 native ucontext prefix, measured by compositor/src/backend/ps5/safety.c. */
    if (context) {
        const mcontext_t *mc = &((const struct {
            unsigned char native_prefix[64]; mcontext_t machine;
        } *)context)->machine;
        if (mc->mc_len >= 256 && mc->mc_len <= 2048) pc = (uintptr_t)mc->mc_rip;
    }
#elif defined(__x86_64__) && defined(REG_RIP)
    if (context) pc = (uintptr_t)((ucontext_t *)context)->uc_mcontext.gregs[REG_RIP];
#endif
    if (!pc) { atomic_fetch_add_explicit(&invalid_pcs, 1, memory_order_relaxed); return; }
    unsigned index = atomic_fetch_add_explicit(&samples, 1, memory_order_relaxed);
    if (index < MAX_SAMPLES) atomic_store_explicit(&pcs[index], pc, memory_order_relaxed);
}
static int profiler_start(void)
{
    struct sigaction sa = {.sa_sigaction = sample_pc, .sa_flags = SA_SIGINFO};
    struct itimerval timer = {.it_interval = {.tv_usec = 10000},
                              .it_value = {.tv_usec = 10000}};
    sigemptyset(&sa.sa_mask);
    return sigaction(SIGPROF, &sa, NULL) || setitimer(ITIMER_PROF, &timer, NULL) ? -1 : 0;
}
static void profiler_stop(void)
{
    struct itimerval zero = {0};
    setitimer(ITIMER_PROF, &zero, NULL);
    unsigned count_samples = atomic_load(&samples);
    if (count_samples > MAX_SAMPLES) count_samples = MAX_SAMPLES;
    fprintf(stderr, "self SIGPROF samples=%u invalid=%u histogram=",
            count_samples, atomic_load(&invalid_pcs));
    for (unsigned i = 0; i < count_samples; i++) {
        uintptr_t pc = atomic_load(&pcs[i]);
        if (!pc) continue;
        bool seen = false;
        unsigned count = 1;
        for (unsigned j = 0; j < i; j++) if (atomic_load(&pcs[j]) == pc) seen = true;
        if (seen) continue;
        for (unsigned j = i + 1; j < count_samples; j++)
            if (atomic_load(&pcs[j]) == pc) count++;
        fprintf(stderr, " 0x%" PRIxPTR ":%u", pc, count);
    }
    fputc('\n', stderr);
}
static uint64_t nanos(clockid_t id)
{
    struct timespec ts;
    if (clock_gettime(id, &ts)) return 0;
    return (uint64_t)ts.tv_sec * 1000000000u + ts.tv_nsec;
}
static int exact_read(int fd, void *data, size_t size)
{
    unsigned char *p = data;
    while (size) {
        ssize_t n = read(fd, p, size);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) return -1;
        p += n; size -= (size_t)n;
    }
    return 0;
}
static int exact_write(int fd, const void *data, size_t size)
{
    const unsigned char *p = data;
    while (size) {
        ssize_t n = send(fd, p, size, MSG_NOSIGNAL);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) return -1;
        p += n; size -= (size_t)n;
    }
    return 0;
}
static int exact_pwrite(int fd, const unsigned char *buf, size_t size, uint64_t offset)
{
    if (offset > INT64_MAX || size > INT64_MAX - offset) return -1;
    while (size) {
        ssize_t n = pwrite(fd, buf, size, (off_t)offset);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) return -1;
        buf += n; size -= (size_t)n; offset += (size_t)n;
    }
    return 0;
}
static int parse_sha(const char *hex, uint8_t out[32])
{
    if (strlen(hex) != 64) return -1;
    unsigned nonzero = 0;
    for (unsigned i = 0; i < 32; i++) {
        unsigned a, b;
        char chars[2] = {hex[i * 2], hex[i * 2 + 1]};
        for (unsigned j = 0; j < 2; j++) {
            char c = chars[j];
            if (c >= '0' && c <= '9') a = (unsigned)(c - '0');
            else if (c >= 'a' && c <= 'f') a = (unsigned)(c - 'a' + 10);
            else if (c >= 'A' && c <= 'F') a = (unsigned)(c - 'A' + 10);
            else return -1;
            if (!j) b = a;
        }
        out[i] = (uint8_t)((b << 4) | a);
        nonzero |= out[i];
    }
    return nonzero ? 0 : -1;
}
static struct connection *lookup(struct replay *r, uint64_t id, bool create)
{
    if (!id) return NULL;
    for (unsigned i = 0; i < MAX_CONNECTIONS; i++)
        if (r->conn[i].open && r->conn[i].id == id) return &r->conn[i];
    if (!create) return NULL;
    for (unsigned i = 0; i < MAX_CONNECTIONS; i++)
        if (!r->conn[i].open) {
            struct connection *c = &r->conn[i];
            *c = (struct connection){.id = id, .sock = -1, .incoming = -1,
                                     .open = true};
            return c;
        }
    return NULL;
}
static struct sync_fd *sync_get(struct connection *c, uint64_t slot, bool create)
{
    if (!slot) return NULL;
    for (struct sync_fd *s = c->syncs; s; s = s->next)
        if (s->slot == slot) return s;
    if (!create) return NULL;
    struct sync_fd *s = calloc(1, sizeof(*s));
    if (!s) return NULL;
    s->slot = slot; s->fd = -1;
    s->next = c->syncs; c->syncs = s;
    return s;
}
static void sync_free(struct connection *c)
{
    struct sync_fd *s = c->syncs;
    while (s) {
        struct sync_fd *next = s->next;
        if (s->fd >= 0) close(s->fd);
        free(s);
        s = next;
    }
    c->syncs = NULL;
}
/* Validation traverses the WHOLE file before any GPU work. Payload size is
 * bounded, records are strictly ordered, and no data after END is accepted. */
static int validate(struct replay *r, const uint8_t source[32], const uint8_t dso[32])
{
    struct stat st;
    if (fstat(r->trace, &st) || st.st_size < (off_t)sizeof(r->file) ||
        exact_read(r->trace, &r->file, sizeof(r->file)) ||
        memcmp(r->file.magic, PS5WL_GPU_TRACE_MAGIC, 8) ||
        r->file.version != PS5WL_GPU_TRACE_VERSION ||
        r->file.header_bytes != sizeof(r->file) ||
        r->file.file_limit_bytes < sizeof(r->file) ||
        (uint64_t)st.st_size > r->file.file_limit_bytes ||
        memcmp(source, r->file.gpud_source_sha256, 32) ||
        memcmp(dso, r->file.mesa_dso_sha256, 32)) return -1;
    bool ended = false;
    uint64_t last_time = r->file.started_monotonic_ns;
    uint64_t chunk_conn = 0;
    for (;;) {
        struct ps5wl_gpu_trace_record rec;
        ssize_t n = read(r->trace, &rec, sizeof(rec));
        if (!n) break;
        if (n < 0 && errno == EINTR) continue;
        if (n < 0 || (size_t)n != sizeof(rec) || ended ||
            rec.sequence != r->count + 1 || rec.monotonic_ns < last_time ||
            rec.payload_bytes > PS5WL_GPU_TRACE_MAX_CHUNK ||
            rec.payload_bytes > (uint64_t)st.st_size - (uint64_t)lseek(r->trace, 0, SEEK_CUR)) return -1;
        r->count++; last_time = rec.monotonic_ns;
        if (rec.kind == PS5WL_GPU_TRACE_INCOMPLETE ||
            rec.kind < PS5WL_GPU_TRACE_OPEN || rec.kind > PS5WL_GPU_TRACE_FD_SIGNAL ||
            rec.flags & ~(PS5WL_GPU_TRACE_TO_GPUD | PS5WL_GPU_TRACE_TO_CLIENT |
                          PS5WL_GPU_TRACE_CHUNK_BEGIN | PS5WL_GPU_TRACE_CHUNK_END |
                          PS5WL_GPU_TRACE_FD_SYNC) ||
            (chunk_conn && rec.connection_id != chunk_conn)) return -1;
        if (rec.kind == PS5WL_GPU_TRACE_END) {
            if (rec.payload_bytes || rec.connection_id || rec.flags || chunk_conn) return -1;
            ended = true;
        } else {
            struct connection *c = lookup(r, rec.connection_id, rec.kind == PS5WL_GPU_TRACE_OPEN);
            if (!c || (rec.kind == PS5WL_GPU_TRACE_OPEN && c->sock != -1)) return -1;
            if (rec.kind == PS5WL_GPU_TRACE_OPEN) {
                if (rec.payload_bytes || rec.flags || rec.command ||
                    rec.object || rec.offset) return -1;
                c->sock = 0;
            }
            if (rec.kind == PS5WL_GPU_TRACE_CLOSE) {
                if (rec.payload_bytes || rec.flags || c->timing_pending) return -1;
                sync_free(c);
                c->open = false;
            }
            if (rec.kind == PS5WL_GPU_TRACE_REQUEST || rec.kind == PS5WL_GPU_TRACE_RESPONSE) {
                uint32_t direction = rec.kind == PS5WL_GPU_TRACE_REQUEST ?
                    PS5WL_GPU_TRACE_TO_GPUD : PS5WL_GPU_TRACE_TO_CLIENT;
                if ((rec.flags & 3u) != direction || !rec.payload_bytes ||
                    (!rec.object || rec.object > 64u * 1024u * 1024u + 24u) ||
                    rec.offset != c->partial_done ||
                    rec.offset > rec.object ||
                    rec.payload_bytes > rec.object - rec.offset ||
                    (chunk_conn && (chunk_conn != rec.connection_id ||
                                    c->partial_kind != rec.kind ||
                                    c->partial_command != rec.command ||
                                    c->partial_total != rec.object)) ||
                    (!!(rec.flags & PS5WL_GPU_TRACE_CHUNK_BEGIN) != !c->partial_done) ||
                    (!!(rec.flags & PS5WL_GPU_TRACE_CHUNK_END) !=
                     (rec.offset + rec.payload_bytes == rec.object))) return -1;
                if (!rec.offset) {
                    uint32_t h[13] = {0};
                    bool raw_get = rec.kind == PS5WL_GPU_TRACE_RESPONSE && rec.command == 4u;
                    bool raw_metadata = rec.kind == PS5WL_GPU_TRACE_RESPONSE &&
                                        rec.command == CMD_RESOURCE_CREATE_BLOB &&
                                        rec.object == 24;
                    if (!raw_get) {
                        size_t hdr = rec.kind == PS5WL_GPU_TRACE_REQUEST && rec.command == 5u ? 52 :
                                     rec.kind == PS5WL_GPU_TRACE_REQUEST &&
                                     rec.command == CMD_STAGING_PUSH ? 24 : 8;
                        if (rec.payload_bytes < hdr ||
                            pread(r->trace, h, hdr, lseek(r->trace, 0, SEEK_CUR)) != (ssize_t)hdr)
                            return -1;
                        if (!raw_metadata) {
                            uint64_t bytes = rec.kind == PS5WL_GPU_TRACE_REQUEST &&
                                             rec.command == CMD_CREATE_RENDERER ?
                                             h[0] : (uint64_t)h[0] * 4;
                            if (rec.kind == PS5WL_GPU_TRACE_REQUEST && rec.command == 5u) {
                                bytes = 44u + h[12];
                                if (h[0] != 11u + ((uint64_t)h[12] + 3) / 4) return -1;
                            } else if (rec.kind == PS5WL_GPU_TRACE_REQUEST &&
                                       rec.command == CMD_STAGING_PUSH) {
                                bytes = 16u + h[5];
                                if (h[0] != 4u + ((uint64_t)h[5] + 3) / 4) return -1;
                            } else if (rec.kind == PS5WL_GPU_TRACE_RESPONSE &&
                                       rec.command == 0x107u && rec.object >= 12) {
                                bytes = rec.object - 8;
                                if (h[0] != 1u + (bytes - 4u + 3u) / 4) return -1;
                            }
                            if (h[1] != rec.command || bytes + 8 != rec.object) return -1;
                        }
                    }
                    c->partial_total = rec.object;
                    c->partial_command = rec.command;
                    c->partial_kind = rec.kind;
                    if (rec.kind == PS5WL_GPU_TRACE_REQUEST && c->timing_pending)
                        return -1;
                }
                c->partial_done += rec.payload_bytes;
                if (c->partial_done == c->partial_total) {
                    c->partial_done = 0; c->partial_total = 0; chunk_conn = 0;
                    if (rec.kind == PS5WL_GPU_TRACE_REQUEST) {
                        c->command = rec.command;
                        c->timing_pending = true;
                    }
                } else chunk_conn = rec.connection_id;
            } else if (rec.kind == PS5WL_GPU_TRACE_TIMING) {
                if (rec.payload_bytes != 16 || rec.flags || rec.offset || rec.object ||
                    !c->timing_pending || c->command != rec.command) return -1;
                c->timing_pending = false;
            } else if (rec.kind == PS5WL_GPU_TRACE_FD_BYTES &&
                       (rec.flags & PS5WL_GPU_TRACE_FD_SYNC)) {
                if (rec.flags != (PS5WL_GPU_TRACE_TO_CLIENT | PS5WL_GPU_TRACE_FD_SYNC) ||
                    rec.payload_bytes || rec.offset || rec.command != 23u ||
                    sync_get(c, rec.object, false)) return -1;
                if (!sync_get(c, rec.object, true)) return -1;
            } else if (rec.kind == PS5WL_GPU_TRACE_FD_SIGNAL) {
                struct sync_fd *s = sync_get(c, rec.object, false);
                if (rec.flags != (PS5WL_GPU_TRACE_TO_CLIENT | PS5WL_GPU_TRACE_FD_SYNC) ||
                    rec.payload_bytes != 1 || rec.offset || rec.command != 23u ||
                    !s || s->signaled) return -1;
                uint8_t byte = 0;
                if (pread(r->trace, &byte, 1, lseek(r->trace, 0, SEEK_CUR)) != 1 ||
                    byte != 1) return -1;
                s->signaled = true;
            } else if (rec.kind == PS5WL_GPU_TRACE_FD_BYTES ||
                       rec.kind == PS5WL_GPU_TRACE_BACKING_BYTES ||
                       rec.kind == PS5WL_GPU_TRACE_VENUS_RING_BYTES) {
                if (rec.offset > UINT64_MAX - rec.payload_bytes ||
                    (rec.kind == PS5WL_GPU_TRACE_FD_BYTES && !rec.payload_bytes) ||
                    (rec.kind == PS5WL_GPU_TRACE_BACKING_BYTES && !rec.payload_bytes) ||
                    (rec.kind == PS5WL_GPU_TRACE_VENUS_RING_BYTES && !rec.payload_bytes) ||
                    (rec.flags != PS5WL_GPU_TRACE_TO_GPUD &&
                     rec.flags != PS5WL_GPU_TRACE_TO_CLIENT)) return -1;
            } else if (rec.flags & (PS5WL_GPU_TRACE_CHUNK_BEGIN |
                                    PS5WL_GPU_TRACE_CHUNK_END | PS5WL_GPU_TRACE_FD_SYNC))
                return -1;
        }
        if (lseek(r->trace, rec.payload_bytes, SEEK_CUR) < 0) return -1;
        r->bytes += rec.payload_bytes;
    }
    if (!ended) return -1;
    for (unsigned i = 0; i < MAX_CONNECTIONS; i++)
        if (r->conn[i].timing_pending) return -1;
    for (unsigned i = 0; i < MAX_CONNECTIONS; i++) {
        sync_free(&r->conn[i]);
        r->conn[i] = (struct connection){.sock = -1, .incoming = -1};
    }
    return lseek(r->trace, sizeof(r->file), SEEK_SET) == (off_t)sizeof(r->file) ? 0 : -1;
}
static int connect_client(const char *path)
{
    struct sockaddr_un addr = {.sun_family = AF_UNIX};
    if (strlen(path) >= sizeof(addr.sun_path)) return -1;
    strcpy(addr.sun_path, path);
    int fd = socket(AF_UNIX, SOCK_STREAM, 0);
    if (fd < 0) return -1;
    if (connect(fd, (struct sockaddr *)&addr, sizeof(addr))) { close(fd); return -1; }
    struct timeval timeout = {.tv_sec = REPLAY_TIMEOUT_MS / 1000};
    if (setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout)) ||
        setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &timeout, sizeof(timeout))) {
        close(fd); return -1;
    }
    return fd;
}
static int receive_fd(int sock)
{
    unsigned char byte;
    char control[CMSG_SPACE(sizeof(int) * 8)];
    struct iovec iov = {.iov_base = &byte, .iov_len = 1};
    struct msghdr msg = {.msg_iov = &iov, .msg_iovlen = 1,
                         .msg_control = control, .msg_controllen = sizeof(control)};
    ssize_t n;
    do { n = recvmsg(sock, &msg, 0); } while (n < 0 && errno == EINTR);
    if (n != 1 || msg.msg_flags & MSG_CTRUNC) return -1;
    int fd = -1;
    for (struct cmsghdr *cm = CMSG_FIRSTHDR(&msg); cm; cm = CMSG_NXTHDR(&msg, cm)) {
        if (cm->cmsg_level != SOL_SOCKET || cm->cmsg_type != SCM_RIGHTS) continue;
        for (size_t i = 0, count = (cm->cmsg_len - CMSG_LEN(0)) / sizeof(int); i < count; i++) {
            int got;
            memcpy(&got, CMSG_DATA(cm) + i * sizeof(int), sizeof(got));
            if (fd < 0) fd = got;
            else close(got);
        }
    }
    return fd;
}
static int send_fd(int sock, int fd)
{
    char byte = 0, control[CMSG_SPACE(sizeof(int))];
    struct iovec iov = {.iov_base = &byte, .iov_len = 1};
    struct msghdr msg = {.msg_iov = &iov, .msg_iovlen = 1,
                         .msg_control = control, .msg_controllen = sizeof(control)};
    struct cmsghdr *cm = CMSG_FIRSTHDR(&msg);
    cm->cmsg_level = SOL_SOCKET; cm->cmsg_type = SCM_RIGHTS;
    cm->cmsg_len = CMSG_LEN(sizeof(int));
    memcpy(CMSG_DATA(cm), &fd, sizeof(fd));
    ssize_t n;
    do { n = sendmsg(sock, &msg, MSG_NOSIGNAL); } while (n < 0 && errno == EINTR);
    return n == 1 ? 0 : -1;
}
static int temp_fd(uint64_t size)
{
    if (size > INT64_MAX) return -1;
#ifdef PS5WL_PS5
    /* Replay is opt-in and already writes its trace under this project-owned
     * directory. Never use the console's shared system scratch. */
    char path[] = "/data/ps5wl/captures/replay-XXXXXX";
    int fd = mkstemp(path);
    if (fd < 0) return -1;
    unlink(path);
#else
    int fd = memfd_create("ps5wl-replay-import", MFD_CLOEXEC);
    if (fd < 0) return -1;
#endif
    if (ftruncate(fd, (off_t)size)) { close(fd); return -1; }
    return fd;
}
static uint32_t word(const unsigned char *p) { uint32_t value; memcpy(&value, p, 4); return value; }
static struct resource *resource_get(struct connection *c, uint32_t id, bool create)
{
    if (!id) return NULL;
    for (struct resource *res = c->resources; res; res = res->next)
        if (res->id == id) return res;
    if (!create) return NULL;
    struct resource *res = calloc(1, sizeof(*res));
    if (!res) return NULL;
    res->id = id;
    res->fd = -1;
    res->next = c->resources;
    c->resources = res;
    return res;
}
static void resources_free(struct connection *c)
{
    struct resource *res = c->resources;
    while (res) {
        struct resource *next = res->next;
        if (res->fd >= 0) close(res->fd);
        free(res);
        res = next;
    }
    c->resources = NULL;
}
static int process(struct replay *r, const struct ps5wl_gpu_trace_record *ev,
                   const unsigned char *payload)
{
    struct connection *c = ev->kind == PS5WL_GPU_TRACE_END ? NULL :
                           lookup(r, ev->connection_id, ev->kind == PS5WL_GPU_TRACE_OPEN);
    if (ev->kind == PS5WL_GPU_TRACE_END) {
        for (unsigned i = 0; i < MAX_CONNECTIONS; i++)
            if (r->conn[i].fd_pending || r->conn[i].staging_data) return -1;
        return 0;
    }
    if (!c) return -1;
    switch (ev->kind) {
    case PS5WL_GPU_TRACE_OPEN:
        c->sock = connect_client(r->socket_path);
        return c->sock < 0 ? -1 : 0;
    case PS5WL_GPU_TRACE_REQUEST: {
        if ((ev->flags & 3u) != PS5WL_GPU_TRACE_TO_GPUD ||
            ev->payload_bytes < 8) return -1;
        uint32_t count = word(payload), cmd = word(payload + 4);
        uint64_t size = cmd == CMD_CREATE_RENDERER ? count : (uint64_t)count * 4;
        if (cmd == 5u && ev->payload_bytes >= 52) size = 44u + word(payload + 48);
        if (cmd == CMD_STAGING_PUSH && ev->payload_bytes >= 24)
            size = 16u + word(payload + 20);
        if (size + 8 != ev->payload_bytes || cmd != ev->command || c->fd_pending) return -1;
        if (c->staging_data) return -1; /* Prior PUSH lost its recorded backing bytes. */
        if (cmd == CMD_CREATE_RENDERER) {
            if (!size || size > sizeof(c->name) || payload[8 + size - 1] ||
                c->name[0]) return -1;
            memcpy(c->name, payload + 8, (size_t)size);
        }
        c->command = cmd;
        if (cmd == CMD_CONTEXT_INIT && size >= 4) c->ctx = word(payload + 8);
        if (size >= 4 && (cmd == CMD_ATTACH_BACKING || cmd == CMD_DETACH_BACKING ||
                          cmd == CMD_STAGING_PUSH || cmd == CMD_RESOURCE_IMPORT ||
                          cmd == 0x102u || cmd == 0x101u || cmd == 0x107u ||
                          cmd == 0x108u || cmd == 3u || cmd == 4u || cmd == 5u))
            c->resource = word(payload + 8);
        if (cmd == CMD_RESOURCE_IMPORT && size == 16) {
            c->pending_size = (uint64_t)word(payload + 12) | ((uint64_t)word(payload + 16) << 32);
            if (!c->resource || !c->pending_size) return -1;
            c->fd_pending = true;
        }
        if (cmd == CMD_RESOURCE_CREATE_BLOB && size >= 24)
            c->pending_size = (uint64_t)word(payload + 16) | ((uint64_t)word(payload + 20) << 32);
        if (cmd == CMD_ATTACH_BACKING && size == 12)
            c->pending_size = (uint64_t)word(payload + 12) | ((uint64_t)word(payload + 16) << 32);
        if (cmd == CMD_STAGING_PUSH && size >= 16 && word(payload + 20)) {
            c->staging_offset = (uint64_t)word(payload + 12) |
                                ((uint64_t)word(payload + 16) << 32);
            c->staging_bytes = word(payload + 20);
            c->staging_seen = 0;
            c->staging_data = payload + 24; /* BACKING_BYTES precedes this reply. */
        }
        c->request_started = nanos(CLOCK_MONOTONIC);
        uint64_t cpu = nanos(CLOCK_THREAD_CPUTIME_ID);
        int rc = exact_write(c->sock, payload, ev->payload_bytes);
        cpu = nanos(CLOCK_THREAD_CPUTIME_ID) - cpu;
        printf("client_send seq=%" PRIu64 " conn=%" PRIu64 " client=%s cmd=%u capset=%u resource=%u client_thread_cpu_ns=%" PRIu64 " renderer_thread_cpu=unavailable\n",
               ev->sequence, c->id, c->name, cmd, c->ctx, c->resource, cpu);
        r->commands++;
        return rc;
    }
    case PS5WL_GPU_TRACE_RESPONSE: {
        if ((ev->flags & 3u) != PS5WL_GPU_TRACE_TO_CLIENT) return -1;
        /* Non-framed direct-pool metadata cannot be regenerated without a
         * real core DMEM_EXPORT. Refuse, do not forge a pool handle. */
        if (ev->payload_bytes == 24 && c->command == CMD_RESOURCE_CREATE_BLOB &&
            word(payload) == 1) {
            fprintf(stderr, "direct-pool blob requires core DMEM_EXPORT; refusing trace\n");
            return -1;
        }
        bool framed = ev->payload_bytes >= 8 &&
            word(payload + 4) == ev->command &&
            (uint64_t)word(payload) * 4 + 8 == ev->payload_bytes;
        if (framed && ev->command == CMD_RESOURCE_CREATE_BLOB && ev->payload_bytes >= 12)
            c->resource = word(payload + 8);
        if (framed && ev->command == CMD_ATTACH_BACKING && ev->payload_bytes == 12 &&
            word(payload + 8) == 0) {
            struct resource *res = resource_get(c, c->resource, true);
            if (!res) return -1;
            res->backing = true; res->size = c->pending_size;
        }
        if (framed && ev->command == CMD_DETACH_BACKING && ev->payload_bytes == 12 &&
            word(payload + 8) == 0) {
            struct resource *res = resource_get(c, c->resource, false);
            if (res) res->backing = false;
        }
        int rc = 0;
        for (size_t done = 0; done < ev->payload_bytes;) {
            size_t chunk = ev->payload_bytes - done;
            if (chunk > PS5WL_GPU_TRACE_MAX_CHUNK) chunk = PS5WL_GPU_TRACE_MAX_CHUNK;
            if (exact_read(c->sock, r->scratch, chunk) ||
                memcmp(r->scratch, payload + done, chunk)) { rc = -1; break; }
            done += chunk;
        }
        if (rc) fprintf(stderr, "reply mismatch seq=%" PRIu64 " conn=%" PRIu64 " cmd=%u\n",
                        ev->sequence, c->id, ev->command);
        if (!rc && c->request_started) {
            uint64_t wall = nanos(CLOCK_MONOTONIC) - c->request_started;
            printf("client_roundtrip seq=%" PRIu64 " cmd=%u capset=%u resource=%u wall_ns=%" PRIu64 " renderer_thread_cpu=unavailable\n",
                   ev->sequence, c->command, c->ctx, c->resource, wall);
            if (wall > UINT64_C(50000000))
                fprintf(stderr, "SLOW client_roundtrip seq=%" PRIu64 " cmd=%u capset=%u resource=%u wall_ms=%.3f renderer_thread_cpu=unavailable\n",
                        ev->sequence, c->command, c->ctx, c->resource, wall / 1e6);
            c->request_started = 0;
        }
        return rc ? -1 : 0;
    }
    case PS5WL_GPU_TRACE_FD_BYTES:
        if (ev->flags & PS5WL_GPU_TRACE_FD_SYNC) {
            if (ev->flags != (PS5WL_GPU_TRACE_TO_CLIENT | PS5WL_GPU_TRACE_FD_SYNC) ||
                ev->payload_bytes || ev->command != 23u ||
                sync_get(c, ev->object, false)) return -1;
            struct sync_fd *s = sync_get(c, ev->object, true);
            if (!s) return -1;
            s->fd = receive_fd(c->sock);
            s->capture_ns = ev->monotonic_ns;
            s->replay_ns = nanos(CLOCK_MONOTONIC);
            return s->fd < 0 ? -1 : 0;
        }
        if (ev->flags == PS5WL_GPU_TRACE_TO_GPUD) {
            if (!c->fd_pending || ev->object != c->resource ||
                ev->offset != c->incoming_end ||
                ev->offset + ev->payload_bytes > c->pending_size) return -1;
            if (c->incoming < 0) c->incoming = temp_fd(c->pending_size);
            if (c->incoming < 0 || exact_pwrite(c->incoming, payload, ev->payload_bytes, ev->offset)) return -1;
            c->incoming_end += ev->payload_bytes;
            if (c->incoming_end == c->pending_size) {
                int rc = send_fd(c->sock, c->incoming);
                close(c->incoming); c->incoming = -1; c->incoming_end = 0; c->fd_pending = false;
                return rc;
            }
            return 0;
        }
        if (ev->flags != PS5WL_GPU_TRACE_TO_CLIENT || ev->object > UINT32_MAX ||
            ev->offset > INT64_MAX || ev->payload_bytes > INT64_MAX - ev->offset) return -1;
        struct resource *res = resource_get(c, (uint32_t)ev->object, true);
        if (!res) return -1;
        if (res->fd < 0) res->fd = receive_fd(c->sock);
        if (res->fd < 0) return -1;
        if (!ev->payload_bytes) return 0; /* SCM_RIGHTS for a pollable sync fd. */
        unsigned char *got = malloc(ev->payload_bytes);
        if (!got) return -1;
        ssize_t n = pread(res->fd, got, ev->payload_bytes, (off_t)ev->offset);
        int rc = n != (ssize_t)ev->payload_bytes || memcmp(got, payload, ev->payload_bytes);
        free(got);
        if (rc) fprintf(stderr, "FD content mismatch seq=%" PRIu64 " resource=%" PRIu64 " offset=%" PRIu64 "\n",
                        ev->sequence, ev->object, ev->offset);
        return rc ? -1 : 0;
    case PS5WL_GPU_TRACE_BACKING_BYTES: {
        if (ev->flags != PS5WL_GPU_TRACE_TO_GPUD || ev->object > UINT32_MAX)
            return -1;
        struct resource *res = resource_get(c, (uint32_t)ev->object, false);
        if (res && res->backing && c->staging_data &&
            c->command == CMD_STAGING_PUSH && ev->object == c->resource &&
            ev->offset == c->staging_offset + c->staging_seen &&
            ev->payload_bytes <= c->staging_bytes - c->staging_seen &&
            !memcmp(payload, c->staging_data + c->staging_seen, ev->payload_bytes)) {
            c->staging_seen += ev->payload_bytes;
            if (c->staging_seen == c->staging_bytes) c->staging_data = NULL;
            return 0; /* Original vtest PUSH already wrote these exact bytes. */
        }
#if defined(PS5WL_GPUD) && defined(PS5WL_GPUD_REPLAY_TIMING) && PS5WL_GPUD_REPLAY_TIMING
        if (res && res->backing)
            return gpud_vtest_replay_staging_write(res->id, ev->offset,
                                                    payload, ev->payload_bytes) ? -1 : 0;
#endif
        if (res && res->fd >= 0 &&
            !exact_pwrite(res->fd, payload, ev->payload_bytes, ev->offset))
            return 0;
        fprintf(stderr, "unmapped backing seq=%" PRIu64 " object=%" PRIu64 " (no public gpud staging address)\n",
                ev->sequence, ev->object);
        return -1;
    }
    case PS5WL_GPU_TRACE_FD_SIGNAL: {
        struct sync_fd *s = sync_get(c, ev->object, false);
        if (ev->flags != (PS5WL_GPU_TRACE_TO_CLIENT | PS5WL_GPU_TRACE_FD_SYNC) ||
            ev->command != 23u || ev->payload_bytes != 1 ||
            !s || s->fd < 0 || s->signaled) return -1;
        struct pollfd p = {.fd = s->fd, .events = POLLIN};
        int ready;
        do { ready = poll(&p, 1, REPLAY_TIMEOUT_MS); } while (ready < 0 && errno == EINTR);
        unsigned char real = 0;
        if (ready != 1 || !(p.revents & POLLIN) ||
            exact_read(s->fd, &real, 1) || real != payload[0]) return -1;
        s->signaled = true;
        uint64_t elapsed = nanos(CLOCK_MONOTONIC) - s->replay_ns;
        printf("real_sync slot=%" PRIu64 " conn=%" PRIu64 " replay_signal_latency_ns=%" PRIu64 " capture_signal_latency_ns=%" PRIu64 "\n",
               ev->object, c->id, elapsed, ev->monotonic_ns - s->capture_ns);
        return 0;
    }
    case PS5WL_GPU_TRACE_VENUS_RING_BYTES:
        /* A ring object is not an exported vtest descriptor. If the capture
         * omits its underlying resource identity, no legitimate mapping is
         * available to a no-core client. */
        fprintf(stderr, "unmapped Venus ring seq=%" PRIu64 " ring=%" PRIu64 " (resource mapping absent)\n",
                ev->sequence, ev->object);
        return -1;
    case PS5WL_GPU_TRACE_TIMING: {
        uint64_t times[2];
        if (ev->payload_bytes != sizeof(times) || ev->command != c->command) return -1;
        memcpy(times, payload, sizeof(times));
        printf("captured_gpud_worker seq=%" PRIu64 " cmd=%u capset=%u resource=%u capture_wall_ns=%" PRIu64 " capture_worker_thread_cpu_ns=%" PRIu64 "\n",
               ev->sequence, ev->command, c->ctx, c->resource, times[0], times[1]);
        return 0;
    }
    case PS5WL_GPU_TRACE_CLOSE:
        if (c->fd_pending) return -1;
        if (c->sock >= 0) close(c->sock);
        if (c->incoming >= 0) close(c->incoming);
        resources_free(c);
        sync_free(c);
        *c = (struct connection){.sock = -1, .incoming = -1};
        return 0;
    default: return -1;
    }
}
#if !defined(PS5WL_GPUD) || !defined(PS5WL_GPUD_REPLAY_TIMING) || !PS5WL_GPUD_REPLAY_TIMING
#error "Native wire replay requires the real virgl renderer and gpud worker timing"
#endif
static void renderer_timing(uint64_t connection, uint32_t command,
                            uint64_t wall_ns, uint64_t cpu_ns, void *opaque)
{
    (void)opaque;
    printf("renderer_command conn=%" PRIu64 " cmd=%u wall_ns=%" PRIu64
           " worker_thread_cpu_ns=%" PRIu64 "\n", connection, command,
           wall_ns, cpu_ns);
    if (wall_ns > UINT64_C(50000000))
        fprintf(stderr, "SLOW renderer_command conn=%" PRIu64 " cmd=%u wall_ms=%.3f"
                " worker_thread_cpu_ms=%.3f\n", connection, command,
                wall_ns / 1e6, cpu_ns / 1e6);
}

int main(int argc, char **argv)
{
    bool check_only = argc == 5 && !strcmp(argv[1], "--validate");
    if (!check_only && argc != 6) {
        fprintf(stderr, "usage: %s TRACE VTEST_SOCKET RENDER_SOCKET SOURCE_SHA256 RADV_SHA256\n"
                        "       %s --validate TRACE SOURCE_SHA256 RADV_SHA256\n", argv[0], argv[0]);
        return 2;
    }
    uint8_t source[32], dso[32];
    if (parse_sha(argv[check_only ? 3 : 4], source) ||
        parse_sha(argv[check_only ? 4 : 5], dso)) {
        fputs("expected source and RADV SHA256 must be nonzero 64-digit hex\n", stderr);
        return 2;
    }
    struct replay r = {.trace = open(argv[check_only ? 2 : 1], O_RDONLY),
                       .socket_path = check_only ? NULL : argv[2]};
    if (r.trace < 0 || validate(&r, source, dso)) {
        fputs("trace rejected: incomplete, malformed, or provenance mismatch\n", stderr);
        if (r.trace >= 0) close(r.trace);
        return 2;
    }
    if (check_only) {
        printf("trace valid events=%" PRIu64 " payload_bytes=%" PRIu64 "\n", r.count, r.bytes);
        close(r.trace);
        return 0;
    }
    struct ps5wl_gpud_config config = {.vtest_path = argv[2], .render_path = argv[3]};
    gpud_vtest_set_replay_timing_callback(renderer_timing, NULL);
    int rc = ps5wl_gpud_start(&config);
    if (rc) { fprintf(stderr, "gpud start failed: %d\n", rc); close(r.trace); return 1; }
    if (!rc) {
        rc = ps5wl_gpud_require_virgl();
        if (rc) fprintf(stderr, "real virgl renderer unavailable: %d\n", rc);
    }
    if (!rc) {
        if (profiler_start()) { fputs("SIGPROF unavailable\n", stderr); rc = -1; }
        else r.profile_enabled = true;
    }
    unsigned char *payload = malloc(PS5WL_GPU_TRACE_MAX_CHUNK), *frame = NULL;
    r.scratch = payload;
    size_t frame_capacity = 0, frame_used = 0;
    if (!payload) rc = -1;
    while (!rc) {
        struct ps5wl_gpu_trace_record ev;
        if (exact_read(r.trace, &ev, sizeof(ev)) ||
            exact_read(r.trace, payload, ev.payload_bytes)) { rc = -1; break; }
        if (ev.kind == PS5WL_GPU_TRACE_REQUEST || ev.kind == PS5WL_GPU_TRACE_RESPONSE) {
            if (ev.flags & PS5WL_GPU_TRACE_CHUNK_BEGIN) {
            if (ev.kind == PS5WL_GPU_TRACE_RESPONSE &&
                (ev.flags & PS5WL_GPU_TRACE_CHUNK_BEGIN)) {
                struct connection *owner = lookup(&r, ev.connection_id, false);
                if (owner && owner->staging_data) {
                    if (ev.command != CMD_STAGING_PUSH || ev.payload_bytes < 12 ||
                        word(payload) != 1 || word(payload + 4) != CMD_STAGING_PUSH ||
                        !word(payload + 8)) { rc = -1; break; }
                    owner->staging_data = NULL; /* Failed PUSH has no backing event. */
                }
            }
                if (frame_used) { rc = -1; break; }
                if (ev.object > frame_capacity) {
                    unsigned char *larger = realloc(frame, (size_t)ev.object);
                    if (!larger) { rc = -1; break; }
                    frame = larger; frame_capacity = (size_t)ev.object;
                }
            }
            if (!frame || frame_used != ev.offset ||
                ev.payload_bytes > frame_capacity - frame_used) { rc = -1; break; }
            memcpy(frame + frame_used, payload, ev.payload_bytes);
            frame_used += ev.payload_bytes;
            if (!(ev.flags & PS5WL_GPU_TRACE_CHUNK_END)) continue;
            struct ps5wl_gpu_trace_record complete = ev;
            complete.payload_bytes = (uint32_t)frame_used;
            complete.offset = 0;
            rc = process(&r, &complete, frame);
            frame_used = 0;
        } else {
            if (frame_used) { rc = -1; break; }
            rc = process(&r, &ev, payload);
        }
        if (rc || ev.kind == PS5WL_GPU_TRACE_END) break;
    }
    free(frame);
    free(payload);
    for (unsigned i = 0; i < MAX_CONNECTIONS; i++) {
        if (r.conn[i].sock >= 0) close(r.conn[i].sock);
        if (r.conn[i].incoming >= 0) close(r.conn[i].incoming);
        resources_free(&r.conn[i]);
        sync_free(&r.conn[i]);
    }
    int stopped = ps5wl_gpud_stop(REPLAY_TIMEOUT_MS);
    gpud_vtest_set_replay_timing_callback(NULL, NULL);
    if (r.profile_enabled) profiler_stop();
    close(r.trace);
    fprintf(stderr, "replay commands=%" PRIu64 " events=%" PRIu64 " payload_bytes=%" PRIu64 " status=%d stop=%d\n",
            r.commands, r.count, r.bytes, rc, stopped);
    return rc || stopped ? 1 : 0;
}
