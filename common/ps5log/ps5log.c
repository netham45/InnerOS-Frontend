#define _POSIX_C_SOURCE 200809L
#include "ps5log.h"

#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <netinet/in.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>
#include <stdatomic.h>

#define RING_LINES 256
#define LINE_BYTES 1024
#define MAX_CLIENTS 16
_Static_assert(ATOMIC_INT_LOCK_FREE == 2, "fatal logger requires lock-free fd slots");
static _Atomic int emergency_fds[MAX_CLIENTS]; /* descriptor+1; zero is empty */
static struct client *active_clients;

static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
static char ring[RING_LINES][LINE_BYTES];
static size_t lengths[RING_LINES];
static uint64_t next_line;
static char log_name[64] = "ps5wl";
static int listener = -1;
static void (*_Atomic tick_fn)(void);

struct client {
    int fd;
    uint64_t next;
    /* Unsent bytes owned by the client: the suffix of a line the socket took
     * only partly (the ring slot may be overwritten while it is blocked) and
     * the lapped-client notice. Flushed before the next ring line, so lines
     * are never spliced. */
    char tail[2 * LINE_BYTES];
    size_t tail_len, tail_off;
    /* Lines skipped by laps and not yet reported: one notice carries the total
     * once the tail is empty, so repeated laps can never overflow the buffer
     * and drop a count. */
    uint64_t lost_pending;
};

/* Whole unsent lines that lapped clients skipped, all clients, since start. */
static atomic_ullong relay_lost_lines;
unsigned long long ps5log_relay_lost_lines(void) {
    return atomic_load_explicit(&relay_lost_lines, memory_order_relaxed);
}
#ifdef PS5LOG_TEST
static atomic_int test_hold_first;
void ps5log_test_hold_first(int hold); /* test-only; declared by test/server.c */
void ps5log_test_hold_first(int hold) {
    atomic_store_explicit(&test_hold_first, hold, memory_order_relaxed);
}
#endif

static uint64_t monotonic_ms(void) {
    struct timespec now;
    if (clock_gettime(CLOCK_MONOTONIC, &now) != 0)
        return 0;
    return (uint64_t)now.tv_sec * 1000 + (uint64_t)now.tv_nsec / 1000000;
}

static int nonblocking(int fd) {
    int flags = fcntl(fd, F_GETFL, 0);
    return flags < 0 ? -1 : fcntl(fd, F_SETFL, flags | O_NONBLOCK);
}

static int suppress_sigpipe(int fd) {
#if defined(SO_NOSIGPIPE)
    int one = 1;
    return setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof(one));
#else
    (void)fd;
    return 0;
#endif
}

static void disconnect_client(struct client *client) {
    atomic_store_explicit(&emergency_fds[client - active_clients], 0, memory_order_relaxed);
    close(client->fd);
    client->fd = -1;
}

static void *serve(void *unused) {
    (void)unused;
    struct client clients[MAX_CLIENTS];
    active_clients = clients;
    for (size_t i = 0; i < MAX_CLIENTS; ++i)
        clients[i].fd = -1;
#if defined(PS5WL_PF) && PS5WL_PF
    int replay_pending = 0;
#endif
    uint64_t last_tick_ms = monotonic_ms();
    for (;;) {
        struct pollfd incoming = { .fd = listener, .events = POLLIN };
#if defined(PS5WL_PF) && PS5WL_PF
        int ready = poll(&incoming, 1, replay_pending ? 0 : 10);
        replay_pending = 0;
#else
        int ready = poll(&incoming, 1, 10);
#endif
        if (ready > 0 && (incoming.revents & POLLIN)) {
            /* Bounded acceptance keeps a busy listener from starving delivery. */
            for (size_t accepted = 0; accepted < MAX_CLIENTS; ++accepted) {
                int fd = accept(listener, NULL, NULL);
                if (fd < 0)
                    break;
                if (nonblocking(fd) < 0 || suppress_sigpipe(fd) < 0) {
                    close(fd);
                    continue;
                }
                size_t i;
                for (i = 0; i < MAX_CLIENTS && clients[i].fd >= 0; ++i) {}
                if (i == MAX_CLIENTS) {
                    close(fd);
                    continue;
                }
                pthread_mutex_lock(&lock);
                clients[i].next = next_line > RING_LINES ? next_line - RING_LINES : 0;
                clients[i].tail_len = clients[i].tail_off = 0;
                clients[i].lost_pending = 0;
                clients[i].fd = fd;
                atomic_store_explicit(&emergency_fds[i], fd + 1, memory_order_relaxed);
                pthread_mutex_unlock(&lock);
            }
        }
        for (size_t i = 0; i < MAX_CLIENTS; ++i) {
            struct client *client = &clients[i];
            if (client->fd < 0)
                continue;
            pthread_mutex_lock(&lock);
            /* A client more than a ring behind lost only whole unsent lines (a
             * partly sent one lives in its tail). Skip it to the oldest retained
             * line, keep the connection (a reconnect loses a second or more of
             * everything, PF window headers included) and tell it how much it lost. */
            if (next_line - client->next > RING_LINES) {
                const uint64_t oldest = next_line - RING_LINES;
                const uint64_t lost = oldest - client->next;

                client->next = oldest;
                client->lost_pending += lost;
                atomic_fetch_add_explicit(&relay_lost_lines, lost, memory_order_relaxed);
            }
#ifdef PS5LOG_TEST
            if (i == 0 && atomic_load_explicit(&test_hold_first, memory_order_relaxed)) {
                pthread_mutex_unlock(&lock);
                continue;
            }
#endif
#if defined(PS5WL_PF) && PS5WL_PF
            unsigned sends = 0;
#endif
            while (client->next < next_line || client->tail_len || client->lost_pending) {
#if defined(PS5WL_PF) && PS5WL_PF
                /* A large reconnect backlog must not hold the producer lock
                 * across an entire replay, even if every send succeeds. */
                if (sends++ == 64) {
                    replay_pending = 1;
                    break;
                }
#endif
                int flags = 0;
#ifdef MSG_NOSIGNAL
                flags |= MSG_NOSIGNAL;
#endif
                if (!client->tail_len && client->lost_pending) {
                    int n = snprintf(client->tail, sizeof(client->tail),
                                     "[%" PRIu64 " ms] %s: ps5log: client lapped, lost %" PRIu64 " lines\n",
                                     monotonic_ms(), log_name, client->lost_pending);
                    if (n > 0 && (size_t)n < sizeof(client->tail)) {
                        client->tail_len = (size_t)n;
                        client->tail_off = 0;
                    }
                    client->lost_pending = 0;
                }
                if (client->tail_len) {
                    ssize_t done = send(client->fd, client->tail + client->tail_off,
                                        client->tail_len - client->tail_off, flags);
                    if (done < 0 && errno == EINTR)
                        continue;
                    if (done < 0 && (errno == EAGAIN || errno == EWOULDBLOCK))
                        break;
                    if (done <= 0) {
                        disconnect_client(client);
                        break;
                    }
                    client->tail_off += (size_t)done;
                    if (client->tail_off == client->tail_len)
                        client->tail_len = client->tail_off = 0;
                    continue;
                }
                size_t slot = client->next % RING_LINES;
                ssize_t sent = send(client->fd, ring[slot], lengths[slot], flags);
                if (sent < 0 && errno == EINTR)
                    continue;
                if (sent < 0 && (errno == EAGAIN || errno == EWOULDBLOCK))
                    break;
                if (sent <= 0) {
                    disconnect_client(client);
                    break;
                }
                if ((size_t)sent < lengths[slot]) {
                    client->tail_len = lengths[slot] - (size_t)sent;
                    client->tail_off = 0;
                    memcpy(client->tail, ring[slot] + sent, client->tail_len);
                }
                client->next++;
            }
            pthread_mutex_unlock(&lock);
            if (client->fd >= 0) {
                char byte;
                ssize_t n = recv(client->fd, &byte, 1, 0);
                if (n == 0 || (n < 0 && errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR))
                    disconnect_client(client);
            }
        }
        uint64_t now = monotonic_ms();
        if (now - last_tick_ms >= 2000) {
            last_tick_ms = now;
            void (*tick)(void) = atomic_load_explicit(&tick_fn, memory_order_acquire);
            if (tick) tick();
        }
    }
    return NULL;
}

int ps5log_init(const char *name, uint16_t port) {
    pthread_mutex_lock(&lock);
    if (listener >= 0) {
        pthread_mutex_unlock(&lock);
        errno = EALREADY;
        return -1;
    }
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0)
        goto fail;
    int one = 1;
    struct sockaddr_in address;
    memset(&address, 0, sizeof(address));
    address.sin_family = AF_INET;
    address.sin_addr.s_addr = htonl(INADDR_ANY);
    address.sin_port = htons(port);
    if (setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one)) < 0 ||
        nonblocking(fd) < 0 || bind(fd, (struct sockaddr *)&address, sizeof(address)) < 0 ||
        listen(fd, MAX_CLIENTS) < 0)
        goto fail;
#if !defined(MSG_NOSIGNAL) && !defined(SO_NOSIGPIPE)
    if (signal(SIGPIPE, SIG_IGN) == SIG_ERR)
        goto fail;
#endif
    listener = fd;
    pthread_attr_t attr;
    int rc = pthread_attr_init(&attr);
    if (rc) {
        errno = rc;
        listener = -1;
        goto fail;
    }
    rc = pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
    pthread_t thread;
    if (!rc)
        rc = pthread_create(&thread, &attr, serve, NULL);
    pthread_attr_destroy(&attr);
    if (rc) {
        errno = rc;
        listener = -1;
        goto fail;
    }
    snprintf(log_name, sizeof(log_name), "%s", name && *name ? name : "ps5wl");
    for (char *p = log_name; *p; ++p)
        if (*p == '\n' || *p == '\r') *p = '_';
    pthread_mutex_unlock(&lock);
    return 0;
fail:;
    int saved = errno;
    if (fd >= 0)
        close(fd);
    pthread_mutex_unlock(&lock);
    errno = saved;
    return -1;
}

int ps5log_wait_client(unsigned timeout_ms) {
    unsigned waited = 0;
    for (;;) {
        for (size_t i = 0; i < MAX_CLIENTS; ++i)
            if (atomic_load_explicit(&emergency_fds[i], memory_order_relaxed))
                return 0;
        if (waited >= timeout_ms) {
            errno = ETIMEDOUT;
            return -1;
        }
        int interval = timeout_ms - waited > 10 ? 10 : (int)(timeout_ms - waited);
        (void)poll(NULL, 0, interval);
        waited += (unsigned)interval;
    }
}

void ps5log(const char *fmt, ...) {
    char message[4096];
    va_list args;
    va_start(args, fmt);
    int n = vsnprintf(message, sizeof(message), fmt, args);
    va_end(args);
    if (n < 0)
        return;
    pthread_mutex_lock(&lock);
    const char *start = message;
    do {
        const char *end = strchr(start, '\n');
        size_t remaining = end ? (size_t)(end - start) : strlen(start);
#if defined(PS5WL_PF) && PS5WL_PF && !defined(PS5WL_PS5)
        const int packed_pf = !strncmp(start, "pfb ", 4);
#endif
        /* Split oversized physical lines rather than losing their suffixes. */
        do {
            size_t slot = next_line % RING_LINES;
            int prefix = snprintf(ring[slot], LINE_BYTES, "[%" PRIu64 " ms] %s: ",
                                  monotonic_ms(), log_name);
            size_t count = LINE_BYTES - (size_t)prefix - 2;
            if (count > remaining)
                count = remaining;
            memcpy(ring[slot] + prefix, start, count);
            lengths[slot] = (size_t)prefix + count + 1;
            ring[slot][lengths[slot] - 1] = '\n';
            ring[slot][lengths[slot]] = '\0';
#ifndef PS5WL_PS5
#if defined(PS5WL_PF) && PS5WL_PF
            if (!packed_pf || listener < 0)
#endif
                fwrite(ring[slot], 1, lengths[slot], stderr);
#endif
            next_line++;
            start += count;
            remaining -= count;
        } while (remaining);
        if (!end)
            break;
        start = end + 1;
    } while (*start);
#ifndef PS5WL_PS5
    fflush(stderr);
#endif
    pthread_mutex_unlock(&lock);
}
/* Profiling is never allowed to turn a slow TCP subscriber into a large
 * native backlog. Reserve a few slots for the window's clock/drop metadata. */
int ps5log_pf(const char *fmt, ...) {
    char message[960]; /* one packed "pfb" line: fits LINE_BYTES with the prefix */
    va_list args;
    va_start(args, fmt);
    int n = vsnprintf(message, sizeof(message), fmt, args);
    va_end(args);
    if (n < 0 || (size_t)n >= sizeof(message))
        return 0;
    pthread_mutex_lock(&lock);
    unsigned clients = 0;
    if (active_clients)
        for (size_t i = 0; i < MAX_CLIENTS; ++i) {
            struct client *client = &active_clients[i];
            if (client->fd < 0)
                continue;
            ++clients;
            if (next_line - client->next >= RING_LINES - 4) {
                pthread_mutex_unlock(&lock);
                return 0;
            }
        }
#ifdef PS5WL_PS5
    if (!clients) {
        pthread_mutex_unlock(&lock);
        return 0;
    }
#else
    (void)clients;
#endif
    size_t slot = next_line % RING_LINES;
    int prefix = snprintf(ring[slot], LINE_BYTES, "[%" PRIu64 " ms] %s: ",
                          monotonic_ms(), log_name);
    size_t length = (size_t)prefix + (size_t)n + 1;
    if (length >= LINE_BYTES) {
        pthread_mutex_unlock(&lock);
        return 0;
    }
    memcpy(ring[slot] + prefix, message, (size_t)n);
    ring[slot][length - 1] = '\n';
    ring[slot][length] = '\0';
    lengths[slot] = length;
    ++next_line;
#ifndef PS5WL_PS5
    fwrite(ring[slot], 1, length, stderr);
    fflush(stderr);
#endif
    pthread_mutex_unlock(&lock);
    return 1;
}

void ps5log_flush_wait(int ms) {
    if (ms <= 0)
        return;
    struct timespec delay = { .tv_sec = ms / 1000, .tv_nsec = (ms % 1000) * 1000000L };
    while (nanosleep(&delay, &delay) != 0 && errno == EINTR) {}
}

void ps5log_emergency_write(const char *message, size_t length) {
#ifndef PS5WL_PS5
    (void)write(STDERR_FILENO, message, length);
#endif
    for (size_t i = 0; i < MAX_CLIENTS; ++i) {
        int fd = atomic_load_explicit(&emergency_fds[i], memory_order_relaxed) - 1;
        if (fd < 0) continue;
        int flags = 0; /* Every published client descriptor is O_NONBLOCK. */
#ifdef MSG_NOSIGNAL
        flags |= MSG_NOSIGNAL;
#endif
        (void)send(fd, message, length, flags);
    }
}
void ps5log_set_tick(void (*tick)(void)) {
    atomic_store_explicit(&tick_fn, tick, memory_order_release);
}

/* ---- descriptor 2 drain ---- */
static atomic_ullong drain_bytes, drain_lines;
static pthread_mutex_t drain_lock = PTHREAD_MUTEX_INITIALIZER;
static char drain_last[256];
static void forward_stderr(const char *line, size_t length, int fragment) {
#ifndef PS5WL_PS5
    /* Host ps5log mirrors to stderr; its own prefixed lines must not loop. */
    if (length && line[0] == '[') return;
#endif
    if (length) ps5log("stderr%s: %.*s", fragment ? " fragment" : "", (int)length, line);
}


static void *drain_main(void *arg) {
    const int rd = (int)(intptr_t)arg;
    char buf[4096], line[769]; /* Leave room for ps5log's TCP prefix and stderr label. */
    size_t used = 0;
    for (;;) {
        ssize_t n = read(rd, buf, sizeof(buf));
        if (n < 0 && errno == EINTR)
            continue;
        if (n <= 0)
            break;
        atomic_fetch_add_explicit(&drain_bytes, (unsigned long long)n, memory_order_relaxed);
        for (ssize_t i = 0; i < n; ++i) {
            if (buf[i] == '\n') {
                line[used] = '\0';
                atomic_fetch_add_explicit(&drain_lines, 1, memory_order_relaxed);
                pthread_mutex_lock(&drain_lock);
                size_t count = used < sizeof(drain_last)-1 ? used : sizeof(drain_last)-1;
                memcpy(drain_last, line, count);
                drain_last[count] = '\0';
                pthread_mutex_unlock(&drain_lock);
                forward_stderr(line, used, 0);
                used = 0;
            } else {
                if (used == sizeof(line)-1) {
                    forward_stderr(line, used, 1);
                    used = 0;
                }
                line[used++] = buf[i];
            }
        }
    }
    forward_stderr(line, used, 0);
    close(rd);
    return NULL;
}

int ps5log_drain_stderr(char *was, size_t was_size) {
    struct stat st;
    if (was && was_size) {
        if (fstat(STDERR_FILENO, &st))
            snprintf(was, was_size, "closed(errno=%d)", errno);
        else if (S_ISCHR(st.st_mode))
            snprintf(was, was_size, "char rdev=0x%llx", (unsigned long long)st.st_rdev);
        else if (S_ISSOCK(st.st_mode))
            snprintf(was, was_size, "socket");
        else if (S_ISFIFO(st.st_mode))
            snprintf(was, was_size, "fifo");
        else if (S_ISREG(st.st_mode))
            snprintf(was, was_size, "file size=%lld", (long long)st.st_size);
        else
            snprintf(was, was_size, "mode=0%o", (unsigned)st.st_mode);
    }
    int fds[2];
    if (pipe(fds))
        return -1;
    (void)fcntl(fds[0], F_SETFD, FD_CLOEXEC);
    pthread_attr_t attr;
    pthread_t thread;
    int rc = pthread_attr_init(&attr);
    if (!rc)
        rc = pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
    if (!rc)
        rc = pthread_create(&thread, &attr, drain_main, (void *)(intptr_t)fds[0]);
    if (!rc)
        pthread_attr_destroy(&attr);
    if (rc) {
        close(fds[0]);
        close(fds[1]);
        errno = rc;
        return -1;
    }
    fflush(stderr);
    if (dup2(fds[1], STDERR_FILENO) < 0) {
        int saved = errno;
        close(fds[1]);              /* the drain thread sees EOF and exits */
        errno = saved;
        return -1;
    }
    close(fds[1]);
    (void)nonblocking(STDERR_FILENO);
    return 0;
}

void ps5log_stderr_stats(uint64_t *bytes, uint64_t *lines, char *last, size_t last_size) {
    if (bytes)
        *bytes = atomic_load_explicit(&drain_bytes, memory_order_relaxed);
    if (lines)
        *lines = atomic_load_explicit(&drain_lines, memory_order_relaxed);
    if (last && last_size) {
        pthread_mutex_lock(&drain_lock);
        snprintf(last, last_size, "%s", drain_last);
        pthread_mutex_unlock(&drain_lock);
    }
}
