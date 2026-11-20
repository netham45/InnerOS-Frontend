#include "session_start_async.h"
#include "session.h"

#include <pthread.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <wayland-server-core.h>

struct ps5wl_session_start_job {
    pthread_t thread;
    struct wl_event_source *poll;
    struct ps5wl_session *session;
    ps5wl_session_started_fn started;
    void *started_data;
    atomic_bool done;
    int result;
    bool joined;
};

static void *session_start_worker(void *data) {
    struct ps5wl_session_start_job *job = data;
    job->result = ps5wl_session_start(job->session);
    atomic_store_explicit(&job->done, true, memory_order_release);
    return NULL;
}

static int session_start_poll(void *data) {
    struct ps5wl_session_start_job *job = data;
    if (!atomic_load_explicit(&job->done, memory_order_acquire)) {
        wl_event_source_timer_update(job->poll, 10);
        return 0;
    }
    pthread_join(job->thread, NULL);
    job->joined = true;
    wl_event_source_remove(job->poll);
    job->poll = NULL;
    /* The owner may destroy job inside this callback. Do not touch it after. */
    job->started(job->started_data, job->result);
    return 0;
}

struct ps5wl_session_start_job *ps5wl_session_start_async(
    struct wl_event_loop *loop, struct ps5wl_session *session,
    ps5wl_session_started_fn started, void *started_data) {
    if (!loop || !session || !started) return NULL;
    struct ps5wl_session_start_job *job = calloc(1, sizeof(*job));
    if (!job) return NULL;
    job->session = session;
    job->started = started;
    job->started_data = started_data;
    job->poll = wl_event_loop_add_timer(loop, session_start_poll, job);
    if (!job->poll || wl_event_source_timer_update(job->poll, 10) < 0) {
        if (job->poll) wl_event_source_remove(job->poll);
        free(job);
        return NULL;
    }
    if (pthread_create(&job->thread, NULL, session_start_worker, job) != 0) {
        wl_event_source_remove(job->poll);
        free(job);
        return NULL;
    }
    return job;
}

void ps5wl_session_start_job_destroy(struct ps5wl_session_start_job *job) {
    if (!job) return;
    if (!job->joined) pthread_join(job->thread, NULL);
    if (job->poll) wl_event_source_remove(job->poll);
    free(job);
}
