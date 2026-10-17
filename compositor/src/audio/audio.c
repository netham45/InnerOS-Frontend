/* SPDX-License-Identifier: MIT */
#include "audio.h"
#include "ps5-audio-ring.h"
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <stdbool.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <time.h>
#include <unistd.h>
#ifdef PS5WL_PS5
#include "ps5log.h"
#define audio_log(...) ps5log(__VA_ARGS__)
/* ABI exercised by probes/audio/main.c P1/P2; format 1 = S16 stereo. */
int sceAudioOutInit(void);
int sceAudioOutOpen(int, int, int, uint32_t, uint32_t, uint32_t);
int sceAudioOutOutput(int, const void *);
int sceAudioOutClose(int);
int sceAudioOutSetVolume(int, int, const int32_t *);
#else
#define audio_log(...) do { fprintf(stderr, __VA_ARGS__); fputc('\n', stderr); } while (0)
#endif

static struct {
    pthread_t thread;
    _Atomic bool stop, done;
    _Atomic int port;
    int listener;
    bool started;
} audio = {.listener = -1, .port = -1};

static void close_port(void) {
    int port = atomic_exchange_explicit(&audio.port, -1, memory_order_acq_rel);
#ifdef PS5WL_PS5
    if (port >= 0) sceAudioOutClose(port);
#else
    (void)port;
#endif
}
static int open_port(void) {
#ifdef PS5WL_PS5
    static bool initialized;
    int rc = 0;
    if (!initialized) {
        rc = sceAudioOutInit();
        if (rc < 0) { audio_log("audio: init failed 0x%x", rc); return -1; }
        initialized = true;
    }
    int port = sceAudioOutOpen(0xff, 0, 0, PS5WL_AUDIO_GRAIN, PS5WL_AUDIO_RATE, 1);
    if (port < 0) { audio_log("audio: open failed 0x%x", port); return -1; }
    int32_t volume[8] = {0x8000,0x8000,0x8000,0x8000,0x8000,0x8000,0x8000,0x8000};
    rc = sceAudioOutSetVolume(port, 3, volume);
    if (rc < 0) { sceAudioOutClose(port); return -1; }
#else
    int port = 0;
#endif
    atomic_store_explicit(&audio.port, port, memory_order_release);
    return 0;
}
static int output(const int16_t *samples) {
#ifdef PS5WL_PS5
    int port = atomic_load_explicit(&audio.port, memory_order_acquire);
    return port < 0 ? -1 : sceAudioOutOutput(port, samples);
#else
    (void)samples;
    struct timespec delay = {.tv_nsec = 1000000000L * PS5WL_AUDIO_GRAIN / PS5WL_AUDIO_RATE};
    nanosleep(&delay, NULL);
    return PS5WL_AUDIO_GRAIN;
#endif
}
static struct ps5wl_audio_ring *receive_ring(int client) {
    char byte;
    union { struct cmsghdr align; char bytes[CMSG_SPACE(sizeof(int))]; } control;
    struct iovec iov = {&byte, 1};
    struct msghdr msg = {.msg_iov = &iov, .msg_iovlen = 1,
                        .msg_control = control.bytes, .msg_controllen = sizeof(control.bytes)};
    int fd = -1;
    for (unsigned i = 0; i < 20 && !atomic_load(&audio.stop); i++) {
        struct pollfd pfd = {client, POLLIN, 0};
        if (poll(&pfd, 1, 100) <= 0) continue;
        if (recvmsg(client, &msg, MSG_DONTWAIT) != 1) return NULL;
        for (struct cmsghdr *c = CMSG_FIRSTHDR(&msg); c; c = CMSG_NXTHDR(&msg, c)) {
            if (c->cmsg_level == SOL_SOCKET && c->cmsg_type == SCM_RIGHTS && c->cmsg_len == CMSG_LEN(sizeof(int)))
                memcpy(&fd, CMSG_DATA(c), sizeof(fd));
        }
        break;
    }
    if (fd < 0) return NULL;
    struct stat st;
    if (fstat(fd, &st) < 0 || st.st_size < PS5WL_AUDIO_RING_BYTES || (msg.msg_flags & MSG_CTRUNC)) {
        close(fd); return NULL;
    }
    struct ps5wl_audio_ring *ring = mmap(NULL, PS5WL_AUDIO_RING_BYTES,
        PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    close(fd);
    if (ring == MAP_FAILED) return NULL;
    if (ring->magic != PS5WL_AUDIO_MAGIC || ring->rate != PS5WL_AUDIO_RATE ||
        ring->grain != PS5WL_AUDIO_GRAIN || ring->channels != PS5WL_AUDIO_CHANNELS) {
        munmap(ring, PS5WL_AUDIO_RING_BYTES); return NULL;
    }
    return ring;
}
static void consume(int client, struct ps5wl_audio_ring *ring) {
    /* P3 observed three initially nonblocking Output calls. Pre-fill those
     * plus the first blocking grain before starting the port. */
    for (unsigned i = 0; i < 100 && !atomic_load(&audio.stop); i++) {
        uint32_t read_seq = atomic_load_explicit(&ring->read_seq, memory_order_relaxed);
        uint32_t write_seq = atomic_load_explicit(&ring->write_seq, memory_order_acquire);
        if (write_seq - read_seq >= 4) break;
        struct pollfd pfd = {client, POLLIN, 0};
        if (poll(&pfd, 1, 0) > 0) return;
        struct timespec delay = {.tv_nsec = 1000000};
        nanosleep(&delay, NULL);
    }
    if (atomic_load(&audio.stop)) return;
    if (open_port() < 0) return;
    int16_t samples[PS5WL_AUDIO_GRAIN * PS5WL_AUDIO_CHANNELS];
    uint64_t grains = 0, underruns = 0;
    audio_log("audio: ring connected SHM_ANON %uHz stereo grain=%u", PS5WL_AUDIO_RATE, PS5WL_AUDIO_GRAIN);
    while (!atomic_load_explicit(&audio.stop, memory_order_acquire)) {
        struct pollfd pfd = {client, POLLIN, 0};
        if (poll(&pfd, 1, 0) > 0) break;
        uint32_t read_seq = atomic_load_explicit(&ring->read_seq, memory_order_relaxed);
        uint32_t write_seq = atomic_load_explicit(&ring->write_seq, memory_order_acquire);
        uint32_t queued = write_seq - read_seq;
        if (queued > PS5WL_AUDIO_SLOTS) { audio_log("audio: corrupt ring indices"); break; }
        if (queued) {
            memcpy(samples, ring->samples[read_seq % PS5WL_AUDIO_SLOTS], sizeof(samples));
            atomic_store_explicit(&ring->read_seq, read_seq + 1, memory_order_release);
        } else {
            memset(samples, 0, sizeof(samples));
            underruns++;
        }
        int rc = output(samples);
        if (rc < 0) { audio_log("audio: output failed 0x%x", rc); break; }
        if (++grains == 1 || grains % 11250 == 0)
            audio_log("audio: playing grains=%llu underruns=%llu", (unsigned long long)grains, (unsigned long long)underruns);
    }
    close_port();
    audio_log("audio: disconnected grains=%llu underruns=%llu", (unsigned long long)grains, (unsigned long long)underruns);
}
static void *audio_thread(void *unused) {
    (void)unused;
    while (!atomic_load_explicit(&audio.stop, memory_order_acquire)) {
        struct pollfd pfd = {audio.listener, POLLIN, 0};
        if (poll(&pfd, 1, 100) <= 0) continue;
        int client = accept(audio.listener, NULL, NULL);
        if (client < 0) continue;
        struct ps5wl_audio_ring *ring = receive_ring(client);
        if (ring) {
            consume(client, ring);
            munmap(ring, PS5WL_AUDIO_RING_BYTES);
        }
        close(client);
    }
    close_port();
    atomic_store_explicit(&audio.done, true, memory_order_release);
    return NULL;
}
int ps5wl_audio_start(void) {
    if (audio.started) return 0;
    struct sockaddr_un addr = {.sun_family = AF_UNIX};
    strcpy(addr.sun_path, PS5WL_AUDIO_SOCKET);
    audio.listener = socket(AF_UNIX, SOCK_STREAM, 0);
    if (audio.listener < 0) return -1;
    fcntl(audio.listener, F_SETFD, FD_CLOEXEC);
    fcntl(audio.listener, F_SETFL, O_NONBLOCK);
    unlink(addr.sun_path);
    if (bind(audio.listener, (struct sockaddr *)&addr, sizeof(addr)) < 0 || listen(audio.listener, 1) < 0) {
        close(audio.listener); audio.listener = -1; return -1;
    }
    atomic_store(&audio.stop, false);
    atomic_store(&audio.done, false);
    int rc = pthread_create(&audio.thread, NULL, audio_thread, NULL);
    if (rc) { close(audio.listener); audio.listener = -1; unlink(addr.sun_path); return -1; }
    audio.started = true;
    audio_log("audio: foreground consumer listening %s", PS5WL_AUDIO_SOCKET);
    return 0;
}
void ps5wl_audio_stop(void) {
    if (!audio.started) return;
    atomic_store_explicit(&audio.stop, true, memory_order_release);
    close_port();
    for (unsigned i = 0; i < 50 && !atomic_load_explicit(&audio.done, memory_order_acquire); i++) {
        struct timespec delay = {.tv_nsec = 10000000};
        nanosleep(&delay, NULL);
    }
    if (atomic_load_explicit(&audio.done, memory_order_acquire)) pthread_join(audio.thread, NULL);
    else {
        /* Static state and ring stay alive until LoadExec; no UAF and no
         * unbounded join if platform output fails to return on close. */
        pthread_detach(audio.thread);
        audio_log("audio: consumer shutdown deadline; proceeding to LoadExec");
    }
    close(audio.listener);
    unlink(PS5WL_AUDIO_SOCKET);
    audio.listener = -1;
    /* start is intentionally once per compositor process. */
}
