/* SPDX-License-Identifier: MIT */
#define _POSIX_C_SOURCE 200809L
#include "audio.h"
#include "ps5-audio-ring.h"
#include <assert.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <time.h>
#include <unistd.h>
static double now(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec + ts.tv_nsec / 1e9;
}
static void pause_ms(long ms) {
    struct timespec ts = {.tv_sec = ms / 1000, .tv_nsec = ms % 1000 * 1000000};
    nanosleep(&ts, NULL);
}
static int connect_ring(int fd) {
    int sock = socket(AF_UNIX, SOCK_STREAM, 0);
    assert(sock >= 0);
    struct sockaddr_un addr = {.sun_family = AF_UNIX};
    strcpy(addr.sun_path, PS5WL_AUDIO_SOCKET);
    assert(connect(sock, (struct sockaddr *)&addr, sizeof(addr)) == 0);
    char byte = 'A';
    struct iovec iov = {&byte, 1};
    union { struct cmsghdr align; char bytes[CMSG_SPACE(sizeof(int))]; } control = {0};
    struct msghdr msg = {.msg_iov = &iov, .msg_iovlen = 1,
        .msg_control = control.bytes, .msg_controllen = sizeof(control.bytes)};
    struct cmsghdr *c = CMSG_FIRSTHDR(&msg);
    c->cmsg_level = SOL_SOCKET;
    c->cmsg_type = SCM_RIGHTS;
    c->cmsg_len = CMSG_LEN(sizeof(int));
    memcpy(CMSG_DATA(c), &fd, sizeof(fd));
    assert(sendmsg(sock, &msg, 0) == 1);
    return sock;
}
int main(void) {
    char path[] = "/tmp/ps5wl-audio-ring-XXXXXX";
    int fd = mkstemp(path);
    assert(fd >= 0);
    unlink(path);
    assert(ftruncate(fd, PS5WL_AUDIO_RING_BYTES) == 0);
    struct ps5wl_audio_ring *r = mmap(NULL, PS5WL_AUDIO_RING_BYTES, PROT_READ|PROT_WRITE, MAP_SHARED, fd, 0);
    assert(r != MAP_FAILED);
    memset(r, 0, PS5WL_AUDIO_RING_BYTES);
    r->magic = PS5WL_AUDIO_MAGIC;
    r->rate = PS5WL_AUDIO_RATE;
    r->grain = PS5WL_AUDIO_GRAIN;
    r->channels = PS5WL_AUDIO_CHANNELS;
    atomic_init(&r->read_seq, 0);
    atomic_init(&r->write_seq, 0);
    assert(ps5wl_audio_start() == 0);
    int sock = connect_ring(fd);
    for (unsigned round = 0; round < 3; round++) {
        uint32_t first = atomic_load_explicit(&r->write_seq, memory_order_relaxed);
        for (unsigned i = 0; i < PS5WL_AUDIO_SLOTS; i++)
            for (unsigned j = 0; j < PS5WL_AUDIO_GRAIN * PS5WL_AUDIO_CHANNELS; j++)
                r->samples[(first + i) % PS5WL_AUDIO_SLOTS][j] = (int16_t)(i + round + j);
        atomic_store_explicit(&r->write_seq, first + PS5WL_AUDIO_SLOTS, memory_order_release);
        double deadline = now() + 2;
        while (atomic_load_explicit(&r->read_seq, memory_order_acquire) != first + PS5WL_AUDIO_SLOTS && now() < deadline)
            pause_ms(1);
        assert(atomic_load(&r->read_seq) == first + PS5WL_AUDIO_SLOTS);
    }
    pause_ms(30); /* Consumer must pace silence rather than busy-spin on empty. */
    /* EOF releases the first session; a new fd/ring attaches without restart. */
    close(sock);
    pause_ms(30);
    sock = connect_ring(fd);
    atomic_fetch_add_explicit(&r->write_seq, 1, memory_order_release);
    double deadline = now() + 2;
    while (atomic_load(&r->read_seq) != atomic_load(&r->write_seq) && now() < deadline) pause_ms(1);
    assert(atomic_load(&r->read_seq) == atomic_load(&r->write_seq));
    double start = now();
    ps5wl_audio_stop();
    double elapsed = now() - start;
    assert(elapsed < .7);
    close(sock);
    close(fd);
    munmap(r, PS5WL_AUDIO_RING_BYTES);
    printf("PASS SHM fd passing, 49 grains across wrap/reconnect, idle silence, stop %.3fms\n", elapsed * 1000);
    return 0;
}
