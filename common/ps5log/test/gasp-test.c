/* Host test of the last-gasp UDP channel (common/ps5log/gasp.c).
 *
 *   cc -std=c11 -Wall -Wextra -Werror -pthread -DPS5GASP_PEER_MS=400u -Icommon/ps5log common/ps5log/gasp.c common/ps5log/test/gasp-test.c -o gasp-test && ./gasp-test
 *
 * The test is the console and the PC in one process: the channel is bound on an ephemeral loopback port, the "PC" sockets say gasp-hello to it.
 * Covered: silence without a peer (and the global sequence does not advance), the datagram format and sequence, a source thread's cadence, one thread per
 * source (a hung source does not silence the others), long text cut to one datagram, two peers, peer expiry and re-hello, and the stats counters.
 */
#include "gasp.h"

#include <arpa/inet.h>
#include <errno.h>
#include <netinet/in.h>
#include <poll.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

#define CHECK(x) do { if (!(x)) { fprintf(stderr, "gasp-test failed: %s:%d: %s\n", __FILE__, __LINE__, #x); exit(1); } } while (0)

static void msleep(unsigned ms)
{
    struct timespec t = { ms / 1000, (long)(ms % 1000) * 1000000L };

    while (nanosleep(&t, &t) != 0 && errno == EINTR)
        ;
}

static int pc_socket(void)
{
    struct sockaddr_in a = { .sin_family = AF_INET, .sin_addr.s_addr = htonl(INADDR_LOOPBACK) };
    int fd = socket(AF_INET, SOCK_DGRAM, 0);

    CHECK(fd >= 0 && bind(fd, (struct sockaddr *)&a, sizeof(a)) == 0);
    return fd;
}

static void hello(int fd, uint16_t port)
{
    struct sockaddr_in a = { .sin_family = AF_INET, .sin_port = htons(port), .sin_addr.s_addr = htonl(INADDR_LOOPBACK) };

    CHECK(sendto(fd, "gasp-hello", 10, 0, (struct sockaddr *)&a, sizeof(a)) == 10);
}

/* One datagram within wait_ms, or -1. */
static int get(int fd, char *buf, size_t size, int wait_ms)
{
    struct pollfd p = { .fd = fd, .events = POLLIN };

    if (poll(&p, 1, wait_ms) <= 0)
        return -1;
    ssize_t n = recv(fd, buf, size - 1, 0);

    if (n < 0)
        return -1;
    buf[n] = '\0';
    return (int)n;
}

static void drain(int fd)
{
    char buf[2048];

    while (get(fd, buf, sizeof(buf), 0) >= 0)
        ;
}

static atomic_int tick_active, tick_n, hang;

static void tick(void *ctx)
{
    (void)ctx;
    if (atomic_load(&tick_active))
        ps5gasp_send("tick", "n=%d", atomic_fetch_add(&tick_n, 1));
}

static void hung(void *ctx)
{
    (void)ctx;
    atomic_store(&hang, 1);
    for (;;)
        msleep(1000);       /* a sensor read that never returns */
}

int main(void)
{
    char buf[2048];
    unsigned long long k0, up0;
    int a, b;
    uint16_t port;

    /* before start: nothing to send to */
    CHECK(ps5gasp_send("x", "early") == 0);
    CHECK(ps5gasp_start(0) == 0 && ps5gasp_start(0) == 0);
    port = ps5gasp_port();
    CHECK(port != 0);
    a = pc_socket();

    /* started, no peer yet: nothing is sent and the sequence does not move */
    CHECK(ps5gasp_send("x", "nobody") == 0);
    hello(a, port);
    msleep(20);
    CHECK(ps5gasp_send("core", "pf core hb w=%d o=%d k=%d", 1, -2, 3) > 0);
    CHECK(get(a, buf, sizeof(buf), 500) > 0);
    CHECK(sscanf(buf, "gasp src=core k=%llu up=%llu pf core hb w=1 o=-2 k=3\n", &k0, &up0) == 2);
    CHECK(k0 == 0);                                 /* the datagram refused for lack of a peer did not use a number */
    CHECK(buf[strlen(buf) - 1] == '\n');
    CHECK(ps5gasp_send("core", "second") > 0 && get(a, buf, sizeof(buf), 500) > 0);
    CHECK(strstr(buf, " k=1 ") && strstr(buf, " second\n"));

    /* long text: one datagram, at most PS5GASP_LINE_MAX, still newline terminated */
    {
        char big[4000];

        memset(big, 'z', sizeof(big) - 1);
        big[sizeof(big) - 1] = '\0';
        CHECK(ps5gasp_send("big", "%s", big) > 0);
        int n = get(a, buf, sizeof(buf), 500);

        CHECK(n > 0 && n <= PS5GASP_LINE_MAX && buf[n - 1] == '\n' && strncmp(buf, "gasp src=big ", 13) == 0);
    }

    /* a source thread: cadence, ordering, and a hung source elsewhere does not matter */
    CHECK(ps5gasp_add_source("hung", 10, hung, NULL) == 0);
    CHECK(ps5gasp_add_source("tick", 10, tick, NULL) == 0);
    atomic_store(&tick_active, 1);
    {
        unsigned long long last_k = 0, last_up = 0;
        int seen = 0;
        struct timespec t0, t1;

        clock_gettime(CLOCK_MONOTONIC, &t0);
        while (seen < 8) {
            int n = get(a, buf, sizeof(buf), 500);
            unsigned long long k, up;
            int v;

            CHECK(n > 0);
            if (strncmp(buf, "gasp src=tick ", 14))
                continue;
            CHECK(sscanf(buf, "gasp src=tick k=%llu up=%llu n=%d\n", &k, &up, &v) == 3);
            if (seen) {
                CHECK(k > last_k && up >= last_up);
                CHECK(v >= seen);   /* the source's own counter advances with every send */
            }
            last_k = k;
            last_up = up;
            seen++;
        }
        clock_gettime(CLOCK_MONOTONIC, &t1);
        const long ms = (t1.tv_sec - t0.tv_sec) * 1000 + (t1.tv_nsec - t0.tv_nsec) / 1000000;

        CHECK(ms >= 40 && ms < 400);                /* 8 datagrams at a 10 ms period: not instant, not starved */
    }
    CHECK(atomic_load(&hang) == 1);
    atomic_store(&tick_active, 0);
    msleep(40);
    drain(a);

    /* two peers: both get every datagram */
    b = pc_socket();
    hello(b, port);
    msleep(20);
    CHECK(ps5gasp_send("two", "both") > 0);
    CHECK(get(a, buf, sizeof(buf), 500) > 0 && strstr(buf, " both\n"));
    CHECK(get(b, buf, sizeof(buf), 500) > 0 && strstr(buf, " both\n"));
    {
        struct ps5gasp_stats s;

        ps5gasp_stats(&s);
        CHECK(s.peers == 2 && s.hellos >= 2 && s.sent >= 10 && s.dropped == 0);
    }

    /* a peer that stops saying hello expires; one that keeps going stays */
    for (int i = 0; i < 5; i++) {
        msleep(120);
        hello(b, port);
    }
    drain(a);
    drain(b);
    CHECK(ps5gasp_send("exp", "only-b") > 0);
    CHECK(get(b, buf, sizeof(buf), 500) > 0 && strstr(buf, " only-b\n"));
    CHECK(get(a, buf, sizeof(buf), 100) < 0);
    msleep(PS5GASP_PEER_MS + 150);
    CHECK(ps5gasp_send("exp", "nobody-left") == 0);
    CHECK(get(b, buf, sizeof(buf), 100) < 0);
    {
        struct ps5gasp_stats s;

        ps5gasp_stats(&s);
        CHECK(s.peers == 0);
    }
    /* the console restarts the conversation when the PC says hello again */
    hello(a, port);
    msleep(20);
    CHECK(ps5gasp_send("again", "back") > 0 && get(a, buf, sizeof(buf), 500) > 0 && strstr(buf, " back\n"));
    printf("gasp-test: OK\n");
    return 0;
}
