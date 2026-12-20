#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include "import_service.h"
#include "../../thread_hb.h"

#include <errno.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <sys/eventfd.h>
#include <unistd.h>

#define RING 128

struct job {
	void (*work)(void *);
	void (*done)(void *);
	void *arg;
};

struct ps5_import_svc {
	pthread_t thread;
	bool started;
	void (*thread_init)(void);
	pthread_mutex_t mu;
	pthread_cond_t cv;
	struct job in[RING];
	unsigned in_head, in_tail;
	struct job out[RING];
	unsigned out_head, out_tail;
	bool stop;
	int ev_fd;
	atomic_uint outstanding;
};

static void *worker(void *arg) {
	struct ps5_import_svc *s = arg;

	struct ps5_hb *hb = ps5_hb_register("import", 1000);
	if (s->thread_init != NULL)
		s->thread_init();
	pthread_mutex_lock(&s->mu);
	for (;;) {
		ps5_hb_idle(hb);                /* waiting for work on purpose */
		while (s->in_head == s->in_tail && !s->stop)
			pthread_cond_wait(&s->cv, &s->mu);
		ps5_hb_busy(hb);
		if (s->in_head == s->in_tail) {
			ps5_hb_idle(hb);
			break;                      /* stopped and drained */
		}
		const struct job j = s->in[s->in_head++ % RING];
		pthread_mutex_unlock(&s->mu);
		ps5_hb_enter(hb, "import-work");      /* gpud's scanout lock, the direct-memory map */
		j.work(j.arg);
		ps5_hb_leave(hb);
		pthread_mutex_lock(&s->mu);
		/* The out ring cannot be fuller than the in ring was: a job sits in at most one of them. */
		s->out[s->out_tail++ % RING] = j;
		pthread_mutex_unlock(&s->mu);
		const unsigned long long one = 1;
		ssize_t rc;
		do {
			rc = write(s->ev_fd, &one, sizeof(one));
		} while (rc < 0 && errno == EINTR);
		pthread_mutex_lock(&s->mu);
	}
	pthread_mutex_unlock(&s->mu);
	return NULL;
}

struct ps5_import_svc *ps5_import_svc_create(void (*thread_init)(void)) {
	struct ps5_import_svc *s = calloc(1, sizeof(*s));

	if (s == NULL)
		return NULL;
	s->thread_init = thread_init;
	s->ev_fd = eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK);
	pthread_mutex_init(&s->mu, NULL);
	pthread_cond_init(&s->cv, NULL);
	if (s->ev_fd < 0 || pthread_create(&s->thread, NULL, worker, s) != 0) {
		if (s->ev_fd >= 0)
			close(s->ev_fd);
		free(s);
		return NULL;
	}
	s->started = true;
	return s;
}

bool ps5_import_svc_submit(struct ps5_import_svc *s, void (*work)(void *), void (*done)(void *), void *job) {
	pthread_mutex_lock(&s->mu);
	/* queued + running + finished-but-undispatched jobs stay within RING, so neither ring can overflow */
	const bool ok = !s->stop && atomic_load_explicit(&s->outstanding, memory_order_relaxed) < RING;
	if (ok) {
		s->in[s->in_tail++ % RING] = (struct job){ work, done, job };
		atomic_fetch_add_explicit(&s->outstanding, 1, memory_order_relaxed);
		pthread_cond_signal(&s->cv);
	}
	pthread_mutex_unlock(&s->mu);
	return ok;
}

int ps5_import_svc_event_fd(const struct ps5_import_svc *s) {
	return s->ev_fd;
}

unsigned ps5_import_svc_dispatch(struct ps5_import_svc *s) {
	unsigned n = 0;
	unsigned long long value;
	ssize_t rc;

	do {
		rc = read(s->ev_fd, &value, sizeof(value));
	} while (rc < 0 && errno == EINTR);
	for (;;) {
		struct job j;
		pthread_mutex_lock(&s->mu);
		const bool have = s->out_head != s->out_tail;
		if (have)
			j = s->out[s->out_head++ % RING];
		pthread_mutex_unlock(&s->mu);
		if (!have)
			break;
		atomic_fetch_sub_explicit(&s->outstanding, 1, memory_order_relaxed);
		if (j.done != NULL)
			j.done(j.arg);
		n++;
	}
	return n;
}

unsigned ps5_import_svc_outstanding(const struct ps5_import_svc *s) {
	return atomic_load_explicit(&((struct ps5_import_svc *)s)->outstanding, memory_order_relaxed);
}

void ps5_import_svc_stop(struct ps5_import_svc *s) {
	if (s == NULL || !s->started)
		return;
	pthread_mutex_lock(&s->mu);
	s->stop = true;
	pthread_cond_signal(&s->cv);
	pthread_mutex_unlock(&s->mu);
	pthread_join(s->thread, NULL);
	s->started = false;
}

void ps5_import_svc_destroy(struct ps5_import_svc *s) {
	if (s == NULL)
		return;
	ps5_import_svc_stop(s);
	ps5_import_svc_dispatch(s);
	close(s->ev_fd);
	pthread_mutex_destroy(&s->mu);
	pthread_cond_destroy(&s->cv);
	free(s);
}
