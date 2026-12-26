/* The display thread (display_thread.h). */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include "display_thread.h"
#include "flip_pacing.h"
#include "../../thread_hb.h"

#include <errno.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>
#include <sys/epoll.h>
#include <sys/eventfd.h>
#include <time.h>
#include <unistd.h>

#define MSG_CAP 256
#define EVENT_CAP 8
#define MAX_FDS 2

enum msg_kind { MSG_COMMIT, MSG_RENDER_DONE, MSG_FLIP_EVENT, MSG_RUN };
struct msg {
	enum msg_kind kind;
	unsigned index;
	uint32_t seq;
	bool flag;
	uint64_t when_ns;
	void (*fn)(void *);
	void *arg;
};

struct extra_fd {
	int fd;
	bool (*ready)(void *);
	void *arg;
};

struct ps5_display {
	struct ps5_display_ops ops;
	pthread_t thread;
	bool started;
	int epfd, wake_fd, ev_fd;
	pthread_mutex_t mu;                 /* guards q only; nothing blocks while holding it */
	struct msg q[MSG_CAP];
	unsigned qh, qt;
	atomic_bool stop, enabled, hw_pending_pub;
	atomic_ullong last_guest_present_ns, flips_pub;

	/* display thread only */
	bool video_down;
	bool hw_pending, hw_idle;
	unsigned hw_index;
	uint32_t hw_seq;
	uint64_t hw_since_ns;
	bool q_valid, q_ready;
	uint32_t early_seq;                 /* a render completed before its commit message was processed (the worker runs as soon as W submits it) */
	unsigned q_index;
	uint32_t q_seq;
	unsigned displayed;
	uint64_t flips;
	struct ps5_flip_pacing pacing;
	uint64_t idle_due_ns;
	uint64_t timer_due_ns[PS5_DT_COUNT];
	struct extra_fd fds[MAX_FDS];
	struct ps5_hb *hb;                  /* the heartbeat slot (thread_hb.h) */
	unsigned nfds;

	/* D -> W */
	struct ps5_display_event events[EVENT_CAP];
	atomic_uint event_head, event_tail;
	atomic_ullong idle_completions, idle_when_ns;
	atomic_bool frame_needed;
};

static uint64_t now_ns(void) {
	struct timespec t;
	clock_gettime(CLOCK_MONOTONIC, &t);
	return (uint64_t)t.tv_sec * 1000000000ull + (uint64_t)t.tv_nsec;
}

static void wake_fd(int fd) {
	const uint64_t one = 1;
	ssize_t rc;
	do {
		rc = write(fd, &one, sizeof(one));
	} while (rc < 0 && errno == EINTR);
}

static void drain_fd(int fd) {
	uint64_t value;
	ssize_t rc;
	do {
		rc = read(fd, &value, sizeof(value));
	} while (rc < 0 && errno == EINTR);
}

struct ps5_display *ps5_display_create(const struct ps5_display_ops *ops) {
	struct ps5_display *d = calloc(1, sizeof(*d));

	if (d == NULL)
		return NULL;
	d->ops = *ops;
	d->epfd = d->wake_fd = d->ev_fd = -1;
	pthread_mutex_init(&d->mu, NULL);
	ps5_flip_pacing_init(&d->pacing, ops->period_ns);
	d->epfd = epoll_create1(EPOLL_CLOEXEC);
	d->wake_fd = eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK);
	d->ev_fd = eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK);
	if (d->epfd < 0 || d->wake_fd < 0 || d->ev_fd < 0) {
		ps5_display_destroy(d);
		return NULL;
	}
	struct epoll_event ev = { .events = EPOLLIN, .data.fd = d->wake_fd };
	if (epoll_ctl(d->epfd, EPOLL_CTL_ADD, d->wake_fd, &ev) < 0) {
		ps5_display_destroy(d);
		return NULL;
	}
	return d;
}

void ps5_display_destroy(struct ps5_display *d) {
	if (d == NULL)
		return;
	ps5_display_stop(d);
	if (d->epfd >= 0)
		close(d->epfd);
	if (d->wake_fd >= 0)
		close(d->wake_fd);
	if (d->ev_fd >= 0)
		close(d->ev_fd);
	pthread_mutex_destroy(&d->mu);
	free(d);
}

bool ps5_display_add_fd(struct ps5_display *d, int fd, bool (*ready)(void *), void *arg) {
	if (d->started || d->nfds >= MAX_FDS)
		return false;
	struct epoll_event ev = { .events = EPOLLIN, .data.fd = fd };
	if (epoll_ctl(d->epfd, EPOLL_CTL_ADD, fd, &ev) < 0)
		return false;
	d->fds[d->nfds++] = (struct extra_fd){ fd, ready, arg };
	return true;
}

static bool push(struct ps5_display *d, const struct msg *m) {
	pthread_mutex_lock(&d->mu);
	const bool ok = d->qt - d->qh < MSG_CAP;
	if (ok)
		d->q[d->qt++ % MSG_CAP] = *m;
	pthread_mutex_unlock(&d->mu);
	if (ok)
		wake_fd(d->wake_fd);
	return ok;
}

bool ps5_display_commit(struct ps5_display *d, unsigned index, uint32_t commit_seq, bool deferred) {
	return push(d, &(struct msg){ .kind = MSG_COMMIT, .index = index, .seq = commit_seq, .flag = deferred });
}

bool ps5_display_render_done(struct ps5_display *d, uint32_t commit_seq, bool ok) {
	return push(d, &(struct msg){ .kind = MSG_RENDER_DONE, .seq = commit_seq, .flag = ok });
}

bool ps5_display_flip_event(struct ps5_display *d, uint64_t when_ns) {
	return push(d, &(struct msg){ .kind = MSG_FLIP_EVENT, .when_ns = when_ns });
}

bool ps5_display_run(struct ps5_display *d, void (*fn)(void *), void *arg) {
	return push(d, &(struct msg){ .kind = MSG_RUN, .fn = fn, .arg = arg });
}

void ps5_display_guest_present(struct ps5_display *d, uint64_t t) {
	atomic_store_explicit(&d->last_guest_present_ns, t, memory_order_relaxed);
}

void ps5_display_set_enabled(struct ps5_display *d, bool enabled) {
	atomic_store_explicit(&d->enabled, enabled, memory_order_release);
}

bool ps5_display_hw_pending(const struct ps5_display *d) {
	return atomic_load_explicit(&((struct ps5_display *)d)->hw_pending_pub, memory_order_acquire);
}

uint64_t ps5_display_flips(const struct ps5_display *d) {
	return atomic_load_explicit(&((struct ps5_display *)d)->flips_pub, memory_order_relaxed);
}

int ps5_display_event_fd(const struct ps5_display *d) {
	return d->ev_fd;
}

unsigned ps5_display_take(struct ps5_display *d, struct ps5_display_event *out, unsigned max, uint64_t *idle_completions,
		uint64_t *idle_when_ns, bool *frame_needed) {
	unsigned n = 0;

	drain_fd(d->ev_fd);
	unsigned tail = atomic_load_explicit(&d->event_tail, memory_order_relaxed);
	const unsigned head = atomic_load_explicit(&d->event_head, memory_order_acquire);
	while (tail != head && n < max)
		out[n++] = d->events[tail++ % EVENT_CAP];
	atomic_store_explicit(&d->event_tail, tail, memory_order_release);
	if (tail != head)
		wake_fd(d->ev_fd);          /* more than the caller took */
	if (idle_completions != NULL)
		*idle_completions = atomic_exchange_explicit(&d->idle_completions, 0, memory_order_acq_rel);
	if (idle_when_ns != NULL)
		*idle_when_ns = atomic_load_explicit(&d->idle_when_ns, memory_order_acquire);
	if (frame_needed != NULL)
		*frame_needed = atomic_exchange_explicit(&d->frame_needed, false, memory_order_acq_rel);
	return n;
}

/* ---- display thread: the flip state machine ------------------------------------------------------------------------------------- */

static void publish_hw(struct ps5_display *d) {
	atomic_store_explicit(&d->hw_pending_pub, d->hw_pending, memory_order_release);
}

static int submit_hw(struct ps5_display *d, unsigned index, uint32_t seq, bool idle) {
	if (d->video_down)
		return -1;      /* held until recovery resubmits */
	ps5_hb_enter(d->hb, "SubmitFlip");
	const int rc = d->ops.submit(d->ops.ctx, index, d->flips + 1, seq, idle);
	ps5_hb_leave(d->hb);
	if (rc)
		return rc;
	d->hw_pending = true;
	d->hw_idle = idle;
	d->hw_index = index;
	d->hw_seq = seq;
	d->hw_since_ns = now_ns();
	publish_hw(d);
	if (d->ops.submitted != NULL)
		d->ops.submitted(d->ops.ctx, index, seq, idle);
	return 0;
}

static void try_submit_queued(struct ps5_display *d) {
	if (!d->q_valid || !d->q_ready || d->hw_pending || d->video_down)
		return;
	if (submit_hw(d, d->q_index, d->q_seq, false) == 0)
		d->q_valid = false;     /* else the commit stays queued; recovery resubmits it */
}

static void idle_arm(struct ps5_display *d) {
	const uint64_t t = now_ns();

	d->idle_due_ns = t + (uint64_t)ps5_flip_idle_delay_ms(&d->pacing, t, d->ops.idle_lead_ns) * 1000000ull;
}

static void idle_fire(struct ps5_display *d, uint64_t t) {
	d->idle_due_ns = 0;
	if (d->video_down)
		return;         /* recovery re-arms the idle flip */
	const bool enabled = atomic_load_explicit(&d->enabled, memory_order_acquire);
	if (enabled && ps5_flip_guest_active(atomic_load_explicit(&d->last_guest_present_ns, memory_order_relaxed), t, d->pacing.period_ns)) {
		/* During a continuous stream an idle flip would occupy VideoOut exactly when the guest's next frame needs to be composed. */
		d->idle_due_ns = t + (d->pacing.period_ns + 999999) / 1000000 * 1000000ull;
		return;
	}
	if (!d->hw_pending && !d->q_valid && enabled)
		(void)submit_hw(d, d->displayed, 0, true);
}

static void after_flip(struct ps5_display *d) {
	try_submit_queued(d);
	if (!d->hw_pending && !d->q_valid && atomic_load_explicit(&d->enabled, memory_order_acquire))
		idle_arm(d);
}

static void on_flip_event(struct ps5_display *d, uint64_t when_ns) {
	if (!d->hw_pending)
		return;
	const bool idle = d->hw_idle;
	const uint32_t seq = d->hw_seq;
	const unsigned index = d->hw_index;

	d->hw_pending = false;
	d->hw_since_ns = 0;
	publish_hw(d);
	if (d->ops.flip_completing != NULL)
		d->ops.flip_completing(d->ops.ctx, when_ns, idle);
	ps5_flip_pacing_flip(&d->pacing, when_ns);
	d->displayed = index;
	d->flips++;
	atomic_store_explicit(&d->flips_pub, d->flips, memory_order_relaxed);
	if (d->ops.flip_done != NULL)
		d->ops.flip_done(d->ops.ctx, when_ns, idle, seq, index, d->flips);
	if (!idle) {
		const unsigned head = atomic_load_explicit(&d->event_head, memory_order_relaxed);
		if (head - atomic_load_explicit(&d->event_tail, memory_order_acquire) < EVENT_CAP) {
			d->events[head % EVENT_CAP] = (struct ps5_display_event){ when_ns, d->flips, index, seq };
			atomic_store_explicit(&d->event_head, head + 1, memory_order_release);
		}
	} else {
		atomic_store_explicit(&d->idle_when_ns, when_ns, memory_order_release);
		atomic_fetch_add_explicit(&d->idle_completions, 1, memory_order_acq_rel);
	}
	wake_fd(d->ev_fd);
	after_flip(d);
}

static void process(struct ps5_display *d, const struct msg *m) {
	switch (m->kind) {
	case MSG_COMMIT:
		d->q_valid = true;
		d->q_ready = !m->flag || d->early_seq == m->seq;
		if (d->early_seq == m->seq)
			d->early_seq = 0;
		d->q_index = m->index;
		d->q_seq = m->seq;
		if (d->ops.committed != NULL)
			d->ops.committed(d->ops.ctx, m->index, m->seq, m->flag);
		try_submit_queued(d);
		break;
	case MSG_RENDER_DONE:
		if (d->ops.render_handled != NULL)
			d->ops.render_handled(d->ops.ctx, m->seq, m->flag);
		if (d->q_valid && d->q_seq == m->seq) {
			d->q_ready = true;
			try_submit_queued(d);
		} else {
			d->early_seq = m->seq;
		}
		break;
	case MSG_FLIP_EVENT:
		on_flip_event(d, m->when_ns);
		break;
	case MSG_RUN:
		m->fn(m->arg);
		break;
	}
}

void ps5_display_timer_set(struct ps5_display *d, enum ps5_display_timer which, unsigned delay_ms) {
	d->timer_due_ns[which] = delay_ms == 0 ? 0 : now_ns() + (uint64_t)delay_ms * 1000000ull;
}

void ps5_display_set_video_down(struct ps5_display *d, bool down) {
	d->video_down = down;
}

bool ps5_display_video_down(const struct ps5_display *d) {
	return d->video_down;
}

/* The new handle is registered: whatever flip was in flight on the old one is lost, so submit it again (a commit still waiting for its
 * render submits on its own when the render lands); with nothing pending, restart the idle flips and the frame clock. */
void ps5_display_recovered(struct ps5_display *d) {
	d->video_down = false;
	if (d->hw_pending) {
		ps5_hb_enter(d->hb, "SubmitFlip(recovered)");
		const int rc = d->ops.submit(d->ops.ctx, d->hw_index, d->flips + 1, d->hw_seq, d->hw_idle);
		ps5_hb_leave(d->hb);
		if (rc == 0) {
			d->hw_since_ns = now_ns();
			if (d->ops.submitted != NULL)
				d->ops.submitted(d->ops.ctx, d->hw_index, d->hw_seq, d->hw_idle);
		}
		return;         /* down again: the retry is armed by the hook */
	}
	try_submit_queued(d);
	if (!d->hw_pending && !d->q_valid && atomic_load_explicit(&d->enabled, memory_order_acquire)) {
		idle_arm(d);
		atomic_store_explicit(&d->frame_needed, true, memory_order_release);
		wake_fd(d->ev_fd);
	}
}

uint64_t ps5_display_hw_since_ns(const struct ps5_display *d) { return d->hw_pending ? d->hw_since_ns : 0; }
unsigned ps5_display_hw_index(const struct ps5_display *d) { return d->hw_index; }
uint32_t ps5_display_hw_commit_seq(const struct ps5_display *d) { return d->hw_seq; }
bool ps5_display_commit_queued(const struct ps5_display *d) { return d->q_valid; }
int ps5_display_queued_index(const struct ps5_display *d) { return d->q_valid ? (int)d->q_index : -1; }
void ps5_display_wake(struct ps5_display *d) { wake_fd(d->ev_fd); }
unsigned ps5_display_displayed(const struct ps5_display *d) { return d->displayed; }
uint64_t ps5_display_period_ns(const struct ps5_display *d) { return d->pacing.period_ns; }
void ps5_display_set_period(struct ps5_display *d, uint64_t period_ns) {
	const uint64_t last_flip_ns = d->pacing.last_flip_ns;

	ps5_flip_pacing_init(&d->pacing, period_ns);
	d->pacing.last_flip_ns = last_flip_ns;
}
uint64_t ps5_display_last_flip_ns(const struct ps5_display *d) { return d->pacing.last_flip_ns; }
uint64_t ps5_display_last_guest_present_ns(const struct ps5_display *d) {
	return atomic_load_explicit(&((struct ps5_display *)d)->last_guest_present_ns, memory_order_relaxed);
}

static void *thread_main(void *arg) {
	struct ps5_display *d = arg;

	d->hb = ps5_hb_register("display", 1000);
	if (d->ops.thread_init != NULL)
		d->ops.thread_init(d->ops.ctx);
	while (!atomic_load_explicit(&d->stop, memory_order_acquire)) {
		uint64_t t = now_ns();
		uint64_t next = d->idle_due_ns;
		for (unsigned i = 0; i < PS5_DT_COUNT; i++)
			if (d->timer_due_ns[i] && (next == 0 || d->timer_due_ns[i] < next))
				next = d->timer_due_ns[i];
		int timeout = -1;
		if (next != 0)
			timeout = next <= t ? 0 : (int)((next - t + 999999) / 1000000);
		struct epoll_event evs[1 + MAX_FDS];
		ps5_hb_idle(d->hb);
		const int n = epoll_wait(d->epfd, evs, 1 + MAX_FDS, timeout);
		ps5_hb_busy(d->hb);
		for (int i = 0; i < n; i++) {
			if (evs[i].data.fd == d->wake_fd) {
				drain_fd(d->wake_fd);
				for (;;) {
					struct msg m;
					pthread_mutex_lock(&d->mu);
					const bool have = d->qh != d->qt;
					if (have)
						m = d->q[d->qh++ % MSG_CAP];
					pthread_mutex_unlock(&d->mu);
					if (!have)
						break;
					ps5_hb_enter(d->hb, "message");
					process(d, &m);
					ps5_hb_leave(d->hb);
				}
				continue;
			}
			for (unsigned f = 0; f < d->nfds; f++)
				if (d->fds[f].fd == evs[i].data.fd) {
					ps5_hb_enter(d->hb, "descriptor");
					if (!d->fds[f].ready(d->fds[f].arg)) {
						epoll_ctl(d->epfd, EPOLL_CTL_DEL, d->fds[f].fd, NULL);
						d->fds[f] = d->fds[--d->nfds];
					}
					ps5_hb_leave(d->hb);
					break;
				}
		}
		t = now_ns();
		if (d->idle_due_ns && d->idle_due_ns <= t) {
			ps5_hb_enter(d->hb, "idle-flip");
			idle_fire(d, t);
			ps5_hb_leave(d->hb);
		}
		for (unsigned i = 0; i < PS5_DT_COUNT; i++) {
			if (d->timer_due_ns[i] && d->timer_due_ns[i] <= t) {
				d->timer_due_ns[i] = 0;
				if (d->ops.timer != NULL) {
					ps5_hb_enter(d->hb, "timer");
					d->ops.timer(d->ops.ctx, (enum ps5_display_timer)i, t);
					ps5_hb_leave(d->hb);
				}
			}
		}
	}
	ps5_hb_idle(d->hb);
	if (d->ops.stopping != NULL)
		d->ops.stopping(d->ops.ctx);
	return NULL;
}

int ps5_display_start(struct ps5_display *d) {
	const int rc = pthread_create(&d->thread, NULL, thread_main, d);

	if (rc != 0)
		return -rc;
	d->started = true;
	return 0;
}

void ps5_display_stop(struct ps5_display *d) {
	if (d == NULL || !d->started)
		return;
	atomic_store_explicit(&d->stop, true, memory_order_release);
	wake_fd(d->wake_fd);
	pthread_join(d->thread, NULL);
	d->started = false;
}
