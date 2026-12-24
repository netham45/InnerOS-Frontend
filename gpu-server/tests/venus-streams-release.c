/* A stream job slot keeps its payload buffer for the next job only up to VENUS_STREAMS_KEEP_BYTES (core/venus_streams.c): every one of the 64
 * slots kept the largest buffer it ever got (20-32 MiB of heap on the console).  64 jobs of 512 KiB, run and joined, must leave the heap where
 * it was; small jobs keep their buffers.  Built with core/venus_streams.c and core/venus_place.c. */
#define _GNU_SOURCE
#include <assert.h>
#include <malloc.h>
#include <stdatomic.h>
#include <stdio.h>
#include <string.h>

#include "venus_streams.h"

/* bytes the process heap holds: its arena blocks and its blocks of their own mapping (large ones) */
static size_t heap_bytes(void)
{
    const struct mallinfo2 m = mallinfo2();
    return m.uordblks + m.hblkhd;
}

static atomic_uint ran;

static void run(void *payload, void *user, unsigned worker, uint64_t seq)
{
    (void)payload; (void)user; (void)worker; (void)seq;
    atomic_fetch_add(&ran, 1);
}

static void publish(void *ring, uint32_t head) { (void)ring; (void)head; }

static void jobs(struct venus_streams *q, unsigned count, size_t bytes)
{
    static uint32_t head;
    for (unsigned i = 0; i < count; i++) {
        void *buf = venus_streams_reserve(q, bytes);
        assert(buf);
        memset(buf, 0x5a, bytes);
        assert(venus_streams_submit(q, &head, head));
        head += 16;
        venus_streams_publish(q, head);
    }
    assert(venus_streams_join_all(q));
}

int main(void)
{
    atomic_bool running = true;
    struct venus_streams *q = venus_streams_create(3, &running, run, NULL, NULL, publish, 0);
    assert(q);
    jobs(q, VENUS_STREAMS_JOBS, 4096);                       /* every slot has a small buffer, kept */
    const size_t before = heap_bytes();
    jobs(q, VENUS_STREAMS_JOBS, 512u << 10);
    const long long grown = (long long)heap_bytes() - (long long)before;
    venus_streams_destroy(q);
    printf("venus-streams-release: %u jobs, %u of 512 KiB: the heap grew %lld bytes\n", atomic_load(&ran), VENUS_STREAMS_JOBS, grown);
    if (grown > (long long)(1u << 20)) {
        fprintf(stderr, "venus-streams-release: job slots kept %lld bytes of large payload buffers\n", grown);
        return 1;
    }
    return 0;
}
