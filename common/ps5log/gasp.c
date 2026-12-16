#define _POSIX_C_SOURCE 200809L
#define _DEFAULT_SOURCE
#include "gasp.h"

#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>
#ifdef __FreeBSD__
#include <pthread_np.h>
#endif

struct peer {
    struct sockaddr_in addr;
    uint64_t seen_ms;
    int live;
};

static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
static int sock = -1;
static uint16_t bound_port;
static struct peer peers[PS5GASP_MAX_PEERS];
static atomic_ullong seq, sent_count, dropped_count, hello_count;

static uint64_t mono_ns(void)
{
    struct timespec now;

    if (clock_gettime(CLOCK_MONOTONIC, &now))
        return 0;
    return (uint64_t)now.tv_sec * UINT64_C(1000000000) + (uint64_t)now.tv_nsec;
}

static uint64_t mono_ms(void)
{
    return mono_ns() / UINT64_C(1000000);
}

/* nanosleep, never clock_nanosleep: the console's kernel answers that one with ENOSYS (pf hcpu stopped errno=78). */
static void sleep_ns(uint64_t ns)
{
    struct timespec delay = { (time_t)(ns / UINT64_C(1000000000)), (long)(ns % UINT64_C(1000000000)) };

    while (nanosleep(&delay, &delay) != 0 && errno == EINTR)
        ;
}

static void note_peer(const struct sockaddr_in *from, uint64_t now)
{
    struct peer *slot = NULL;

    for (unsigned i = 0; i < PS5GASP_MAX_PEERS; ++i) {
        struct peer *p = &peers[i];

        if (p->live && p->addr.sin_addr.s_addr == from->sin_addr.s_addr && p->addr.sin_port == from->sin_port) {
            p->seen_ms = now;
            return;
        }
        if (!slot || (!p->live && slot->live) || (p->live == slot->live && p->seen_ms < slot->seen_ms))
            slot = p;
    }
    slot->addr = *from;
    slot->seen_ms = now;
    slot->live = 1;
}

/* Called with the lock held: read every pending hello, drop expired peers. */
static void refresh_peers(uint64_t now)
{
    for (;;) {
        char buf[32];
        struct sockaddr_in from;
        socklen_t from_len = sizeof(from);
        ssize_t n = recvfrom(sock, buf, sizeof(buf), 0, (struct sockaddr *)&from, &from_len);

        if (n < 0)
            break;
        if (from.sin_family == AF_INET && n >= 10 && !memcmp(buf, "gasp-hello", 10)) {
            atomic_fetch_add_explicit(&hello_count, 1, memory_order_relaxed);
            note_peer(&from, now);
        }
    }
    for (unsigned i = 0; i < PS5GASP_MAX_PEERS; ++i)
        if (peers[i].live && now - peers[i].seen_ms > PS5GASP_PEER_MS)
            peers[i].live = 0;
}

int ps5gasp_start(uint16_t port)
{
    struct sockaddr_in address;
    socklen_t length = sizeof(address);
    int fd, flags;

    pthread_mutex_lock(&lock);
    if (sock >= 0) {
        pthread_mutex_unlock(&lock);
        return 0;
    }
    fd = socket(AF_INET, SOCK_DGRAM, 0);
    if (fd < 0)
        goto fail;
    flags = fcntl(fd, F_GETFL, 0);
    if (flags < 0 || fcntl(fd, F_SETFL, flags | O_NONBLOCK) < 0)
        goto fail;
    memset(&address, 0, sizeof(address));
    address.sin_family = AF_INET;
    address.sin_addr.s_addr = htonl(INADDR_ANY);
    address.sin_port = htons(port);
    if (bind(fd, (struct sockaddr *)&address, sizeof(address)) < 0 || getsockname(fd, (struct sockaddr *)&address, &length) < 0)
        goto fail;
    bound_port = ntohs(address.sin_port);
    sock = fd;
    pthread_mutex_unlock(&lock);
    return 0;
fail:;
    const int saved = errno;

    if (fd >= 0)
        close(fd);
    pthread_mutex_unlock(&lock);
    errno = saved;
    return -1;
}

uint16_t ps5gasp_port(void)
{
    return bound_port;
}

int ps5gasp_send(const char *src, const char *fmt, ...)
{
    char text[PS5GASP_LINE_MAX];
    va_list ap;
    int head, body, total, result = 0;
    uint64_t now;

    pthread_mutex_lock(&lock);
    if (sock < 0) {
        pthread_mutex_unlock(&lock);
        return 0;
    }
    now = mono_ms();
    refresh_peers(now);
    unsigned live = 0;

    for (unsigned i = 0; i < PS5GASP_MAX_PEERS; ++i)
        live += peers[i].live ? 1u : 0u;
    if (!live) {
        pthread_mutex_unlock(&lock);
        return 0;
    }
    head = snprintf(text, sizeof(text), "gasp src=%s k=%llu up=%llu ", src,
                    (unsigned long long)atomic_fetch_add_explicit(&seq, 1, memory_order_relaxed), (unsigned long long)now);
    if (head < 0 || (size_t)head >= sizeof(text) - 2) {
        pthread_mutex_unlock(&lock);
        return -1;
    }
    va_start(ap, fmt);
    body = vsnprintf(text + head, sizeof(text) - (size_t)head - 1, fmt, ap);
    va_end(ap);
    if (body < 0) {
        pthread_mutex_unlock(&lock);
        return -1;
    }
    total = head + body;
    if ((size_t)total > sizeof(text) - 2)
        total = (int)sizeof(text) - 2;
    text[total++] = '\n';
    for (unsigned i = 0; i < PS5GASP_MAX_PEERS; ++i) {
        if (!peers[i].live)
            continue;
        if (sendto(sock, text, (size_t)total, 0, (const struct sockaddr *)&peers[i].addr, sizeof(peers[i].addr)) == total) {
            atomic_fetch_add_explicit(&sent_count, 1, memory_order_relaxed);
            result = total;
        } else {
            atomic_fetch_add_explicit(&dropped_count, 1, memory_order_relaxed);
        }
    }
    pthread_mutex_unlock(&lock);
    return result;
}

void ps5gasp_stats(struct ps5gasp_stats *out)
{
    out->sent = atomic_load_explicit(&sent_count, memory_order_relaxed);
    out->dropped = atomic_load_explicit(&dropped_count, memory_order_relaxed);
    out->hellos = atomic_load_explicit(&hello_count, memory_order_relaxed);
    out->peers = 0;
    pthread_mutex_lock(&lock);
    for (unsigned i = 0; i < PS5GASP_MAX_PEERS; ++i)
        out->peers += peers[i].live ? 1u : 0u;
    pthread_mutex_unlock(&lock);
}

struct source {
    char name[16];
    unsigned period_ms;
    ps5gasp_source_fn fn;
    void *ctx;
};

static void *source_main(void *arg)
{
    struct source *s = arg;
    const uint64_t period = (uint64_t)s->period_ms * UINT64_C(1000000);
    uint64_t next = mono_ns();

#ifdef __FreeBSD__
    pthread_set_name_np(pthread_self(), s->name);
#endif
    for (;;) {
        s->fn(s->ctx);
        next += period;
        const uint64_t now = mono_ns();
        if (next < now)
            next = now; /* never catch up: a starved sampler sends the next sample late, not two at once */
        else
            sleep_ns(next - now);
    }
    return NULL;
}

int ps5gasp_add_source(const char *name, unsigned period_ms, ps5gasp_source_fn fn, void *ctx)
{
    pthread_attr_t attr;
    pthread_t thread;
    struct source *s;
    int rc;

    if (!name || !fn || !period_ms)
        return EINVAL;
    s = calloc(1, sizeof(*s));
    if (!s)
        return ENOMEM;
    snprintf(s->name, sizeof(s->name), "gasp-%.10s", name);
    s->period_ms = period_ms;
    s->fn = fn;
    s->ctx = ctx;
    rc = pthread_attr_init(&attr);
    if (!rc) {
        rc = pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
        if (!rc)
            rc = pthread_attr_setstacksize(&attr, 256 * 1024);
        if (!rc)
            rc = pthread_create(&thread, &attr, source_main, s);
        pthread_attr_destroy(&attr);
    }
    if (rc)
        free(s);
    return rc;
}
