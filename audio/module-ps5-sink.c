/* SPDX-License-Identifier: LGPL-2.1-or-later
 * PA IO-thread pattern follows module-null-sink.c @ PulseAudio 17.0.
 * Open, Output and Close run exclusively on the sink IO thread, inside ps5wl. */
#include <config.h>
#include <stdint.h>
#include <pulse/rtclock.h>
#include <pulse/timeval.h>
#include <pulse/xmalloc.h>
#include <pulsecore/module.h>
#include <pulsecore/modargs.h>
#include <pulsecore/sink.h>
#include <pulsecore/thread.h>
#include <pulsecore/thread-mq.h>
#include <pulsecore/rtpoll.h>
#include <pulsecore/log.h>
#include <pthread.h>
#include <sched.h>

#define AUDIO_RATE 48000U
#define AUDIO_GRAIN 256U
#define AUDIO_CHANNELS 2U
#define AUDIO_BYTES (AUDIO_GRAIN * AUDIO_CHANNELS * sizeof(int16_t))

/* ABI proven by probes/audio/main.c P1/P2: format 1=S16 stereo;
 * sceAudioOutOutput returns grain on success, not zero. */
int sceAudioOutInit(void);
int sceAudioOutOpen(int, int, int, uint32_t, uint32_t, uint32_t);
int sceAudioOutOutput(int, const void *);
int sceAudioOutClose(int);
int sceAudioOutSetVolume(int, int, const int32_t *);

PA_MODULE_AUTHOR("ps5_wayland contributors");
PA_MODULE_DESCRIPTION("PS5 foreground sceAudioOut sink");
PA_MODULE_VERSION(PACKAGE_VERSION);
PA_MODULE_LOAD_ONCE(true);
PA_MODULE_USAGE("");

struct userdata {
    pa_module *module;
    pa_sink *sink;
    pa_thread *thread;
    pa_thread_mq mq;
    pa_rtpoll *rtpoll;
    bool mq_ready, initialized;
    int port;
    pa_usec_t retry_at;
    uint64_t grains;
    /* AU1: host-side underrun ledger. gap = time between the ends of two consecutive sceAudioOutOutput calls; the hardware queue holds 3 grains,
     * so a gap of 3 grains or more means the queue ran dry (an audible dropout). Updated and read on the IO thread only. */
    pa_usec_t last_done, max_gap, max_render, max_out;
    uint64_t late, dry, errors, opens;
};

static void close_output(struct userdata *u) {
    if (u->port >= 0) sceAudioOutClose(u->port);
    u->port = -1;
    u->last_done = 0;
}

static int open_output(struct userdata *u) {
    if (!u->initialized) {
        int rc = sceAudioOutInit();
        if (rc < 0) { pa_log_error("sceAudioOutInit failed 0x%x", rc); return -1; }
        u->initialized = true;
    }
    int32_t volume[8] = {0x8000, 0x8000, 0x8000, 0x8000, 0x8000, 0x8000, 0x8000, 0x8000};
    int port = sceAudioOutOpen(0xff, 0, 0, AUDIO_GRAIN, AUDIO_RATE, 1);
    if (port < 0) { pa_log_error("sceAudioOutOpen failed 0x%x", port); return -1; }
    int rc = sceAudioOutSetVolume(port, 3, volume);
    if (rc < 0) {
        pa_log_error("sceAudioOutSetVolume failed 0x%x", rc);
        sceAudioOutClose(port);
        return -1;
    }
    u->port = port;
    u->opens++;
    pa_log_notice("sceAudioOut opened port=0x%x rate=%u grain=%u software volume", port, AUDIO_RATE, AUDIO_GRAIN);
    return 0;
}

static int set_state(pa_sink *sink, pa_sink_state_t state, pa_suspend_cause_t cause) {
    (void)cause;
    if (!PA_SINK_IS_OPENED(state)) close_output(sink->userdata);
    return 0;
}

static int process_msg(pa_msgobject *o, int code, void *data, int64_t offset, pa_memchunk *chunk) {
    if (code == PA_SINK_MESSAGE_GET_LATENCY) {
        /* P3 measured three rapid initial Output calls: hardware prequeue. */
        *(int64_t *)data = 3 * AUDIO_GRAIN * PA_USEC_PER_SEC / AUDIO_RATE;
        return 0;
    }
    return pa_sink_process_msg(o, code, data, offset, chunk);
}

/* The sink has a hard deadline: one sceAudioOutOutput per 256-sample grain (5.33 ms), and every PS5 thread of ours (compositor, gpud, Mesa) runs at
 * the system's 700 where an equal FIFO thread is never preempted. 60 dry events in 18 M grains were measured; run the sink ahead of that band
 * (numerically lower is better): the first step the kernel grants stays, a refusal leaves the thread where it was. A thread already at least this
 * good (or a host kernel whose priorities are not Sony's: its FIFO range is 1..99 and its default 0 is never "worse") is untouched. */
static void raise_priority(void) {
    static const int steps[] = { 690, 695, 699 };
    const pthread_t self = pthread_self();
    struct sched_param param;
    int policy;
    if (pthread_getschedparam(self, &policy, &param)) return;
    const int before = param.sched_priority;
    for (unsigned i = 0; i < sizeof(steps) / sizeof(steps[0]); i++) {
        if (before <= steps[i]) return;
        param.sched_priority = steps[i];
        if (pthread_setschedparam(self, SCHED_FIFO, &param) == 0) {
            pa_log_info("ps5-sink: thread priority %d -> FIFO/%d", before, steps[i]);
            return;
        }
    }
    pa_log_info("ps5-sink: thread priority stays %d (the kernel refused every step)", before);
}

static void thread_func(void *data) {
    struct userdata *u = data;
    raise_priority();
    pa_thread_mq_install(&u->mq);
    for (;;) {
        if (u->sink->thread_info.rewind_requested) pa_sink_process_rewind(u->sink, 0);
        if (PA_SINK_IS_OPENED(u->sink->thread_info.state)) {
            pa_usec_t now = pa_rtclock_now();
            if (u->port < 0 && now >= u->retry_at && open_output(u) < 0)
                u->retry_at = now + PA_USEC_PER_SEC;
            if (u->port >= 0) {
                pa_memchunk chunk;
                const pa_usec_t t0 = pa_rtclock_now();
                pa_sink_render_full(u->sink, AUDIO_BYTES, &chunk);
                const pa_usec_t t1 = pa_rtclock_now();
                const char *samples = pa_memblock_acquire(chunk.memblock);
                int rc = sceAudioOutOutput(u->port, samples + chunk.index);
                const pa_usec_t t2 = pa_rtclock_now();
                pa_memblock_release(chunk.memblock);
                pa_memblock_unref(chunk.memblock);
                if (t1 - t0 > u->max_render) u->max_render = t1 - t0;
                if (t2 - t1 > u->max_out) u->max_out = t2 - t1;
                if (rc >= 0 && u->last_done) {
                    const pa_usec_t grain_us = AUDIO_GRAIN * PA_USEC_PER_SEC / AUDIO_RATE, gap = t2 - u->last_done;
                    if (gap > u->max_gap) u->max_gap = gap;
                    if (gap > grain_us * 3 / 2) u->late++;
                    if (gap >= 3 * grain_us && ++u->dry <= 20)
                        pa_log_notice("fe: audio queue dry gap_us=%llu render_us=%llu out_us=%llu grains=%llu",
                                      (unsigned long long)gap, (unsigned long long)(t1 - t0), (unsigned long long)(t2 - t1),
                                      (unsigned long long)u->grains);
                }
                u->last_done = rc >= 0 ? t2 : 0;
                if (rc < 0) {
                    u->errors++;
                    pa_log_error("sceAudioOutOutput failed 0x%x", rc);
                    close_output(u);
                    u->retry_at = now + PA_USEC_PER_SEC;
                } else if (++u->grains == 1 || u->grains % 11250 == 0) {
                    pa_log_notice("PS5 sink playing direct grains=%llu output=%d", (unsigned long long)u->grains, rc);
                    pa_log_notice("fe: audio grains=%llu late=%llu dry=%llu max_gap_us=%llu max_render_us=%llu max_out_us=%llu err=%llu opens=%llu",
                                  (unsigned long long)u->grains, (unsigned long long)u->late, (unsigned long long)u->dry,
                                  (unsigned long long)u->max_gap, (unsigned long long)u->max_render, (unsigned long long)u->max_out,
                                  (unsigned long long)u->errors, (unsigned long long)u->opens);
                }
            }
            /* Output clocks the stream; still service PA messages each grain.
             * Failure retry sleeps are interruptible by the shutdown message. */
            pa_rtpoll_set_timer_relative(u->rtpoll, u->port >= 0 ? 0 :
                                        AUDIO_GRAIN * PA_USEC_PER_SEC / AUDIO_RATE);
        } else pa_rtpoll_set_timer_disabled(u->rtpoll);
        int ret = pa_rtpoll_run(u->rtpoll);
        if (ret == 0) break;
        if (ret < 0) {
            pa_asyncmsgq_post(u->mq.outq, PA_MSGOBJECT(u->module->core), PA_CORE_MESSAGE_UNLOAD_MODULE, u->module, 0, NULL, NULL);
            pa_asyncmsgq_wait_for(u->mq.inq, PA_MESSAGE_SHUTDOWN);
            break;
        }
    }
    close_output(u);
}

void pa__done(pa_module *m);
int pa__init(pa_module *m) {
    static const char * const valid_args[] = {NULL};
    pa_modargs *args = pa_modargs_new(m->argument, valid_args);
    if (!args) return -1;
    pa_modargs_free(args);
    struct userdata *u = pa_xnew0(struct userdata, 1);
    pa_sink_new_data data;
    pa_sample_spec spec = {PA_SAMPLE_S16LE, AUDIO_RATE, AUDIO_CHANNELS};
    pa_channel_map map;
    m->userdata = u;
    u->module = m;
    u->port = -1;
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
    pa_sink_set_max_request(u->sink, AUDIO_BYTES);
    pa_sink_set_fixed_latency(u->sink, 3 * AUDIO_GRAIN * PA_USEC_PER_SEC / AUDIO_RATE);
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
    pa_xfree(u);
}
