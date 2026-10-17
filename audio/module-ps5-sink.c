/* SPDX-License-Identifier: LGPL-2.1-or-later
 * PA IO-thread pattern follows module-null-sink.c @ PulseAudio 17.0.
 * Output lives in the foreground app: plain elfldr payloads have no app audio
 * context. The SPSC SHM ring keeps daemon and foreground lifetimes separate. */
#include <config.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>
#include <pulse/rtclock.h>
#include <pulse/timeval.h>
#include <pulse/xmalloc.h>
#include <pulsecore/core-util.h>
#include <pulsecore/module.h>
#include <pulsecore/modargs.h>
#include <pulsecore/sink.h>
#include <pulsecore/thread.h>
#include <pulsecore/thread-mq.h>
#include <pulsecore/rtpoll.h>
#include "ps5-audio-ring.h"

/* ABI proven by probes/audio/main.c P1/P2: format 1=S16 stereo;
 * sceAudioOutOutput returns grain on success, not zero. */
int sceAudioOutInit(void);
int sceAudioOutOpen(int, int, int, uint32_t, uint32_t, uint32_t);
int sceAudioOutOutput(int, const void *);
int sceAudioOutClose(int);
int sceAudioOutSetVolume(int, int, const int32_t *);

PA_MODULE_AUTHOR("ps5_wayland contributors");
PA_MODULE_DESCRIPTION("PS5 sceAudioOut sink with foreground ring fallback");
PA_MODULE_VERSION(PACKAGE_VERSION);
PA_MODULE_LOAD_ONCE(true);
PA_MODULE_USAGE("transport=<direct|ring>");

struct userdata {
    pa_module *module;
    pa_sink *sink;
    pa_thread *thread;
    pa_thread_mq mq;
    pa_rtpoll *rtpoll;
    bool mq_ready;
    int socket;
    int port;
    bool direct;
    struct ps5wl_audio_ring *ring;
    pa_usec_t retry_at;
    uint64_t grains;
};

static void disconnect_output(struct userdata *u) {
    if (u->port >= 0) sceAudioOutClose(u->port);
    u->port = -1;
    if (u->socket >= 0) close(u->socket);
    u->socket = -1;
    if (u->ring) munmap(u->ring, PS5WL_AUDIO_RING_BYTES);
    u->ring = NULL;
}

static int connect_output(struct userdata *u) {
    if (u->direct) {
        int32_t volume[8] = {0x8000, 0x8000, 0x8000, 0x8000, 0x8000, 0x8000, 0x8000, 0x8000};
        int port = sceAudioOutOpen(0xff, 0, 0, PS5WL_AUDIO_GRAIN, PS5WL_AUDIO_RATE, 1);
        if (port < 0) {
            pa_log_error("sceAudioOutOpen failed 0x%x", port);
            return -1;
        }
        int rc = sceAudioOutSetVolume(port, 3, volume);
        if (rc < 0) {
            pa_log_error("sceAudioOutSetVolume failed 0x%x", rc);
            sceAudioOutClose(port);
            return -1;
        }
        u->port = port;
        pa_log_notice("sceAudioOut opened port=0x%x rate=%u grain=%u software volume", port, PS5WL_AUDIO_RATE, PS5WL_AUDIO_GRAIN);
        return 0;
    }
    struct sockaddr_un addr = {.sun_family = AF_UNIX};
    int fd = -1, sock = -1;
    struct ps5wl_audio_ring *ring = MAP_FAILED;
    char byte = 'A';
    struct iovec iov = {&byte, 1};
    union { struct cmsghdr align; char bytes[CMSG_SPACE(sizeof(int))]; } control;
    struct msghdr msg = {.msg_iov = &iov, .msg_iovlen = 1,
                        .msg_control = control.bytes, .msg_controllen = sizeof(control.bytes)};
    strcpy(addr.sun_path, PS5WL_AUDIO_SOCKET);
    if ((sock = socket(AF_UNIX, SOCK_STREAM, 0)) < 0) goto fail;
    if (fcntl(sock, F_SETFL, O_NONBLOCK) < 0) goto fail;
    if (connect(sock, (struct sockaddr *)&addr, sizeof(addr)) < 0) goto fail;
    if ((fd = shm_open(SHM_ANON, O_RDWR, 0600)) < 0) goto fail;
    if (ftruncate(fd, PS5WL_AUDIO_RING_BYTES) < 0) goto fail;
    ring = mmap(NULL, PS5WL_AUDIO_RING_BYTES, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if (ring == MAP_FAILED) goto fail;
    memset(ring, 0, PS5WL_AUDIO_RING_BYTES);
    ring->magic = PS5WL_AUDIO_MAGIC;
    ring->rate = PS5WL_AUDIO_RATE;
    ring->grain = PS5WL_AUDIO_GRAIN;
    ring->channels = PS5WL_AUDIO_CHANNELS;
    atomic_init(&ring->write_seq, 0);
    atomic_init(&ring->read_seq, 0);
    memset(control.bytes, 0, sizeof(control.bytes));
    struct cmsghdr *cmsg = CMSG_FIRSTHDR(&msg);
    cmsg->cmsg_level = SOL_SOCKET;
    cmsg->cmsg_type = SCM_RIGHTS;
    cmsg->cmsg_len = CMSG_LEN(sizeof(fd));
    memcpy(CMSG_DATA(cmsg), &fd, sizeof(fd));
    if (sendmsg(sock, &msg, MSG_NOSIGNAL) != 1) goto fail;
    close(fd);
    u->ring = ring;
    u->socket = sock;
    pa_log_notice("PS5 audio connected: SHM_ANON ring, %u Hz stereo grain=%u", PS5WL_AUDIO_RATE, PS5WL_AUDIO_GRAIN);
    return 0;
fail:
    if (ring != MAP_FAILED) munmap(ring, PS5WL_AUDIO_RING_BYTES);
    if (fd >= 0) close(fd);
    if (sock >= 0) close(sock);
    return -1;
}

static int set_state(pa_sink *sink, pa_sink_state_t state, pa_suspend_cause_t cause) {
    struct userdata *u = sink->userdata;
    (void)cause;
    if (!PA_SINK_IS_OPENED(state)) disconnect_output(u);
    return 0;
}

static int process_msg(pa_msgobject *o, int code, void *data, int64_t offset, pa_memchunk *chunk) {
    struct userdata *u = PA_SINK(o)->userdata;
    if (code == PA_SINK_MESSAGE_GET_LATENCY) {
        uint32_t queued = u->ring ? atomic_load_explicit(&u->ring->write_seq, memory_order_relaxed) -
            atomic_load_explicit(&u->ring->read_seq, memory_order_acquire) : 0;
        *(int64_t *)data = (int64_t)(queued + 3) * PS5WL_AUDIO_GRAIN * PA_USEC_PER_SEC / PS5WL_AUDIO_RATE;
        return 0;
    }
    return pa_sink_process_msg(o, code, data, offset, chunk);
}

static void thread_func(void *data) {
    struct userdata *u = data;
    pa_thread_mq_install(&u->mq);
    for (;;) {
        bool active = PA_SINK_IS_OPENED(u->sink->thread_info.state);
        bool refill = false;
        if (u->sink->thread_info.rewind_requested) pa_sink_process_rewind(u->sink, 0);
        if (active) {
            pa_usec_t now = pa_rtclock_now();
            if (u->socket >= 0) {
                struct pollfd pfd = {u->socket, POLLIN, 0};
                if (poll(&pfd, 1, 0) > 0) disconnect_output(u);
            }
            if (!u->ring && u->port < 0 && now >= u->retry_at) {
                if (connect_output(u) < 0) u->retry_at = now + PA_USEC_PER_SEC;
            }
            if (u->port >= 0) {
                pa_memchunk chunk;
                pa_sink_render_full(u->sink, PS5WL_AUDIO_GRAIN * PS5WL_AUDIO_CHANNELS * sizeof(int16_t), &chunk);
                const char *samples = pa_memblock_acquire(chunk.memblock);
                int rc = sceAudioOutOutput(u->port, samples + chunk.index);
                pa_memblock_release(chunk.memblock);
                pa_memblock_unref(chunk.memblock);
                if (rc < 0) {
                    pa_log_error("sceAudioOutOutput failed 0x%x", rc);
                    disconnect_output(u);
                    u->retry_at = now + PA_USEC_PER_SEC;
                } else if (++u->grains == 1 || u->grains % 11250 == 0)
                    pa_log_notice("PS5 sink playing direct grains=%llu output=%d", (unsigned long long)u->grains, rc);
            }
            if (u->ring) {
                uint32_t write_seq = atomic_load_explicit(&u->ring->write_seq, memory_order_relaxed);
                uint32_t read_seq = atomic_load_explicit(&u->ring->read_seq, memory_order_acquire);
                if (write_seq - read_seq < PS5WL_AUDIO_SLOTS) {
                    pa_memchunk chunk;
                    size_t bytes = sizeof(u->ring->samples[0]);
                    pa_sink_render_full(u->sink, bytes, &chunk);
                    const char *samples = pa_memblock_acquire(chunk.memblock);
                    memcpy(u->ring->samples[write_seq % PS5WL_AUDIO_SLOTS], samples + chunk.index, bytes);
                    pa_memblock_release(chunk.memblock);
                    pa_memblock_unref(chunk.memblock);
                    atomic_store_explicit(&u->ring->write_seq, write_seq + 1, memory_order_release);
                    refill = write_seq + 1 - read_seq < 4;
                    if (++u->grains == 1 || u->grains % 11250 == 0)
                        pa_log_notice("PS5 sink playing grains=%llu", (unsigned long long)u->grains);
                }
            }
            /* The consumer is clocked by sceAudioOutOutput. Never spin on a
             * full ring; timer remains interruptible by PA control messages. */
            pa_rtpoll_set_timer_relative(u->rtpoll, u->port >= 0 || refill ? 0 :
                PS5WL_AUDIO_GRAIN * PA_USEC_PER_SEC / PS5WL_AUDIO_RATE);
        } else pa_rtpoll_set_timer_disabled(u->rtpoll);
        int ret = pa_rtpoll_run(u->rtpoll);
        if (ret == 0) break;
        if (ret < 0) {
            pa_asyncmsgq_post(u->mq.outq, PA_MSGOBJECT(u->module->core), PA_CORE_MESSAGE_UNLOAD_MODULE, u->module, 0, NULL, NULL);
            pa_asyncmsgq_wait_for(u->mq.inq, PA_MESSAGE_SHUTDOWN);
            break;
        }
    }
    disconnect_output(u);
}

void pa__done(pa_module *m);
int pa__init(pa_module *m) {
    struct userdata *u = pa_xnew0(struct userdata, 1);
    pa_sink_new_data data;
    pa_sample_spec spec = {PA_SAMPLE_S16LE, PS5WL_AUDIO_RATE, PS5WL_AUDIO_CHANNELS};
    pa_channel_map map;
    m->userdata = u;
    u->module = m;
    u->socket = -1;
    u->port = -1;
    static const char * const valid_args[] = {"transport", NULL};
    pa_modargs *args = pa_modargs_new(m->argument, valid_args);
    if (!args) goto fail;
    const char *transport = pa_modargs_get_value(args, "transport", "ring");
    bool valid = pa_streq(transport, "direct") || pa_streq(transport, "ring");
    u->direct = pa_streq(transport, "direct");
    pa_modargs_free(args);
    if (!valid) goto fail;
    if (u->direct && sceAudioOutInit() < 0) goto fail;
    u->rtpoll = pa_rtpoll_new();
    if (pa_thread_mq_init(&u->mq, m->core->mainloop, u->rtpoll) < 0) goto fail;
    u->mq_ready = true;
    pa_channel_map_init_stereo(&map);
    pa_sink_new_data_init(&data);
    data.driver = __FILE__;
    data.module = m;
    pa_sink_new_data_set_name(&data, "ps5");
    pa_sink_new_data_set_sample_spec(&data, &spec);
    pa_sink_new_data_set_channel_map(&data, &map);
    pa_proplist_sets(data.proplist, PA_PROP_DEVICE_DESCRIPTION, "PS5 Audio Output");
    u->sink = pa_sink_new(m->core, &data, PA_SINK_LATENCY);
    pa_sink_new_data_done(&data);
    if (!u->sink) goto fail;
    u->sink->userdata = u;
    u->sink->parent.process_msg = process_msg;
    u->sink->set_state_in_io_thread = set_state;
    pa_sink_set_asyncmsgq(u->sink, u->mq.inq);
    pa_sink_set_rtpoll(u->sink, u->rtpoll);
    pa_sink_set_max_rewind(u->sink, 0);
    pa_sink_set_max_request(u->sink, sizeof(((struct ps5wl_audio_ring *)0)->samples[0]));
    pa_sink_set_fixed_latency(u->sink, (u->direct ? 3 : 7) *
        PS5WL_AUDIO_GRAIN * PA_USEC_PER_SEC / PS5WL_AUDIO_RATE);
    if (!(u->thread = pa_thread_new("ps5-sink", thread_func, u))) goto fail;
    pa_sink_put(u->sink);
    return 0;
fail:
    pa__done(m);
    return -1;
}

int pa__get_n_used(pa_module *m) {
    struct userdata *u = m->userdata;
    return pa_sink_linked_by(u->sink);
}
void pa__done(pa_module *m) {
    struct userdata *u = m->userdata;
    if (!u) return;
    if (u->sink) pa_sink_unlink(u->sink);
    if (u->thread) {
        pa_asyncmsgq_send(u->mq.inq, NULL, PA_MESSAGE_SHUTDOWN, NULL, 0, NULL);
        pa_thread_free(u->thread);
    }
    if (u->mq_ready) pa_thread_mq_done(&u->mq);
    if (u->sink) pa_sink_unref(u->sink);
    if (u->rtpoll) pa_rtpoll_free(u->rtpoll);
    disconnect_output(u);
    pa_xfree(u);
}
