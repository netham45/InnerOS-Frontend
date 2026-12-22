#include "render_wait.h"
#include "display_pipe.h"
#include "../../thread_hb.h"

#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdlib.h>
#include <unistd.h>

struct ps5_render_wait {
    pthread_t thread;
    pthread_mutex_t lock;
    pthread_cond_t wake;
    bool started, stop, pending;
    uint32_t commit_seq;
    uint64_t point;
    ps5_render_wait_fn wait;
    void *ctx;
    uint64_t timeout_ns;
    void (*thread_init)(void);
    int fd[2];
    void (*on_done)(void *ctx, uint32_t commit_seq, bool ok); /* worker thread, after the pipe is written */
    void *on_done_ctx;
};

static bool write_result(int fd, const struct ps5_render_done *done) {
    for (;;) {
        ssize_t n = write(fd, done, sizeof(*done));
        if (n == (ssize_t)sizeof(*done)) return true;
        if (n < 0 && errno == EINTR) continue;
        return false; /* a pipe of 12-byte results cannot fill: one job at a time */
    }
}

static void *worker(void *arg) {
    struct ps5_render_wait *rw = arg;
    struct ps5_hb *hb = ps5_hb_register("render-wait", 1500);    /* the wait itself is bounded at 2 s */
    if (rw->thread_init) rw->thread_init();
    pthread_mutex_lock(&rw->lock);
    for (;;) {
#if PS5WL_PF
        ps5pf_thread_cpu_tick("render-wait");
#endif
        ps5_hb_idle(hb);
        while (!rw->pending && !rw->stop) pthread_cond_wait(&rw->wake, &rw->lock);
        ps5_hb_busy(hb);
        if (rw->stop) { ps5_hb_idle(hb); break; }
        const uint32_t commit_seq = rw->commit_seq;
        const uint64_t point = rw->point;
        rw->pending = false; /* taken: the next job may be queued while this one waits (the caller keeps one in flight) */
        pthread_mutex_unlock(&rw->lock);
        PCOMP_START(pf_wait);
        ps5_hb_enter(hb, "vkWaitSemaphores");
        struct ps5_render_done done = { commit_seq, rw->wait(rw->ctx, point, rw->timeout_ns) ? 1 : 0 };
        ps5_hb_leave(hb);
        PCOMP_END(COMP_RENDER_DONE, pf_wait, commit_seq, point, done.ok);
        /* The pipe tells the dispatch thread to report the render done (guest image, frame callbacks); the flip is released from on_done, on this thread, so
         * nothing sits between "render complete" and VideoOut. The pipe is written first: whoever handles that flip's completion finds the result in it. */
        write_result(rw->fd[1], &done);
        if (rw->on_done) rw->on_done(rw->on_done_ctx, commit_seq, done.ok != 0);
        pthread_mutex_lock(&rw->lock);
    }
    pthread_mutex_unlock(&rw->lock);
    return NULL;
}

struct ps5_render_wait *ps5_render_wait_create(ps5_render_wait_fn wait, void *ctx, uint64_t timeout_ns,
                                               void (*thread_init)(void)) {
    struct ps5_render_wait *rw = calloc(1, sizeof(*rw));
    if (!rw) return NULL;
    rw->wait = wait; rw->ctx = ctx; rw->timeout_ns = timeout_ns; rw->thread_init = thread_init;
    rw->fd[0] = rw->fd[1] = -1;
    if (pipe(rw->fd) || fcntl(rw->fd[0], F_SETFL, O_NONBLOCK) < 0 ||
        fcntl(rw->fd[0], F_SETFD, FD_CLOEXEC) < 0 || fcntl(rw->fd[1], F_SETFD, FD_CLOEXEC) < 0)
        goto fail;
    if (pthread_mutex_init(&rw->lock, NULL)) goto fail;
    if (pthread_cond_init(&rw->wake, NULL)) { pthread_mutex_destroy(&rw->lock); goto fail; }
    if (pthread_create(&rw->thread, NULL, worker, rw)) {
        pthread_cond_destroy(&rw->wake); pthread_mutex_destroy(&rw->lock);
        goto fail;
    }
    rw->started = true;
    return rw;
fail:;
    const int saved = errno;
    if (rw->fd[0] >= 0) close(rw->fd[0]);
    if (rw->fd[1] >= 0) close(rw->fd[1]);
    free(rw);
    errno = saved;
    return NULL;
}

int ps5_render_wait_fd(const struct ps5_render_wait *rw) { return rw->fd[0]; }

void ps5_render_wait_set_on_done(struct ps5_render_wait *rw, void (*on_done)(void *, uint32_t, bool), void *ctx) {
    rw->on_done_ctx = ctx; rw->on_done = on_done;   /* before the first ps5_render_wait_submit */
}

bool ps5_render_wait_submit(struct ps5_render_wait *rw, uint32_t commit_seq, uint64_t point) {
    PCOMP_START(pf_queue);
    pthread_mutex_lock(&rw->lock);
    const bool ok = !rw->pending && !rw->stop;
    if (ok) {
        rw->pending = true;
        rw->commit_seq = commit_seq;
        rw->point = point;
        pthread_cond_signal(&rw->wake);
    }
    pthread_mutex_unlock(&rw->lock);
#if PS5WL_PF
    if (ok) PCOMP_AT(COMP_WAIT_QUEUE, pf_queue, commit_seq, point, 0);
#endif
    return ok;
}

bool ps5_render_wait_post(struct ps5_render_wait *rw, uint32_t commit_seq) {
    const struct ps5_render_done done = { commit_seq, 1 };
    return write_result(rw->fd[1], &done);
}

bool ps5_render_wait_take(struct ps5_render_wait *rw, struct ps5_render_done *out) {
    for (;;) {
        ssize_t n = read(rw->fd[0], out, sizeof(*out));
        if (n == (ssize_t)sizeof(*out)) return true;
        if (n < 0 && errno == EINTR) continue;
        return false;
    }
}

void ps5_render_wait_destroy(struct ps5_render_wait *rw) {
    if (!rw) return;
    pthread_mutex_lock(&rw->lock);
    rw->stop = true;
    pthread_cond_signal(&rw->wake);
    pthread_mutex_unlock(&rw->lock);
    if (rw->started) pthread_join(rw->thread, NULL);
    pthread_cond_destroy(&rw->wake);
    pthread_mutex_destroy(&rw->lock);
    close(rw->fd[0]);
    close(rw->fd[1]);
    free(rw);
}
