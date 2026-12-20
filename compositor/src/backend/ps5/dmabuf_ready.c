#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include "dmabuf_ready.h"
#include "../../thread_hb.h"

#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>
#include <sys/eventfd.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

#ifndef MSG_NOSIGNAL
#define MSG_NOSIGNAL 0       /* SO_NOSIGPIPE below */
#endif

struct job {
	struct ps5_dmabuf_ready *r;
	int dupfd;                  /* until the relay has asked gpud */
	int out_w;                  /* the write end of the socketpair wlroots reads */
	void *watch;                /* gpud's watch while pending */
	int gevt;                   /* gpud's event fd while pending */
	atomic_bool cancelled;
	atomic_int refs;            /* the relay's and wlroots' (cancel_ready): the second to let go frees it */
	struct job *next;
};

struct ps5_dmabuf_ready {
	struct ps5_dmabuf_ready_ops ops;
	pthread_t thread;
	bool started;
	int wake;
	pthread_mutex_t mu;
	struct job *fresh;
	bool stop;
};

static struct ps5_dmabuf_ready *default_relay;

static void wake_relay(struct ps5_dmabuf_ready *r) {
	const uint64_t one = 1;
	ssize_t rc;
	do {
		rc = write(r->wake, &one, sizeof(one));
	} while (rc < 0 && errno == EINTR);
}

static void job_unref(struct job *j) {
	if (atomic_fetch_sub(&j->refs, 1) == 1)
		free(j);
}

/* The relay is done with the job: the writer is closed (EOF without a byte if none was sent), gpud's watch is gone. */
static void finish(struct job *j) {
	if (j->watch) {
		j->r->ops.cancel(j->watch);
		j->watch = NULL;
	}
	if (j->gevt >= 0) { close(j->gevt); j->gevt = -1; }
	if (j->dupfd >= 0) { close(j->dupfd); j->dupfd = -1; }
	close(j->out_w);
	job_unref(j);
}

static void send_ready(struct job *j) {
	const char one = 1;
	(void)send(j->out_w, &one, 1, MSG_NOSIGNAL);       /* wlroots may already have closed its end */
}

static void *relay(void *arg) {
	struct ps5_dmabuf_ready *r = arg;
	struct ps5_hb *hb = ps5_hb_register("dmabuf-ready", 1000);
	struct job *active = NULL;

	for (;;) {
		uint64_t drain;
		(void)!read(r->wake, &drain, sizeof(drain));
		pthread_mutex_lock(&r->mu);
		struct job *fresh = r->fresh;
		r->fresh = NULL;
		const bool stop = r->stop;
		pthread_mutex_unlock(&r->mu);
		ps5_hb_enter(hb, "gpud-arm");
		while (fresh) {
			struct job *j = fresh;
			fresh = j->next;
			j->next = NULL;
			if (atomic_load(&j->cancelled)) { finish(j); continue; }
			const int rc = r->ops.arm(j->dupfd, &j->watch, &j->gevt);
			close(j->dupfd);
			j->dupfd = -1;
			if (rc == 0) { send_ready(j); finish(j); }
			else if (rc < 0) finish(j);                  /* refused: the reader sees EOF, wlroots reports the lost producer */
			else { j->next = active; active = j; }
		}
		ps5_hb_leave(hb);
		/* pending jobs: cancelled ones go, the rest are polled with the wake fd */
		unsigned n = 0;
		for (struct job **p = &active; *p;) {
			struct job *j = *p;
			if (atomic_load(&j->cancelled)) { *p = j->next; finish(j); continue; }
			n++;
			p = &j->next;
		}
		if (stop && !n && !fresh) {
			pthread_mutex_lock(&r->mu);
			const bool more = r->fresh != NULL;
			pthread_mutex_unlock(&r->mu);
			if (!more) break;
		}
		struct pollfd *pfds = malloc((n + 1) * sizeof(*pfds));
		struct job **jobs = malloc((n + 1) * sizeof(*jobs));
		if (!pfds || !jobs) { free(pfds); free(jobs); struct timespec t = { .tv_nsec = 10000000 }; nanosleep(&t, NULL); continue; }
		pfds[0] = (struct pollfd){ .fd = r->wake, .events = POLLIN };
		unsigned i = 1;
		for (struct job *j = active; j; j = j->next) { pfds[i] = (struct pollfd){ .fd = j->gevt, .events = POLLIN }; jobs[i++] = j; }
		ps5_hb_idle(hb);
		(void)poll(pfds, n + 1, -1);
		ps5_hb_busy(hb);
		for (i = 1; i <= n; i++) {
			if (!(pfds[i].revents & (POLLIN | POLLHUP | POLLERR))) continue;
			struct job *j = jobs[i];
			char byte = 0;
			const ssize_t got = read(j->gevt, &byte, 1);
			if (got == 1 && byte == 1) send_ready(j);   /* anything else: no byte, EOF, the producer was lost */
			for (struct job **p = &active; *p; p = &(*p)->next)
				if (*p == j) { *p = j->next; break; }
			finish(j);
		}
		free(pfds);
		free(jobs);
	}
	ps5_hb_idle(hb);
	return NULL;
}

struct ps5_dmabuf_ready *ps5_dmabuf_ready_create(const struct ps5_dmabuf_ready_ops *ops) {
	struct ps5_dmabuf_ready *r = calloc(1, sizeof(*r));

	if (!r) return NULL;
	r->ops = *ops;
	pthread_mutex_init(&r->mu, NULL);
	r->wake = eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK);
	if (r->wake < 0 || pthread_create(&r->thread, NULL, relay, r)) {
		if (r->wake >= 0) close(r->wake);
		free(r);
		return NULL;
	}
	r->started = true;
	return r;
}

void ps5_dmabuf_ready_destroy(struct ps5_dmabuf_ready *r) {
	if (!r) return;
	if (default_relay == r) default_relay = NULL;
	pthread_mutex_lock(&r->mu);
	r->stop = true;
	pthread_mutex_unlock(&r->mu);
	wake_relay(r);
	pthread_join(r->thread, NULL);
	close(r->wake);
	pthread_mutex_destroy(&r->mu);
	free(r);
}

void ps5_dmabuf_ready_set_default(struct ps5_dmabuf_ready *r) {
	default_relay = r;
}

int ps5_dmabuf_ready_arm(int fd, void **token, int *event_fd) {
	struct ps5_dmabuf_ready *r = default_relay;
	*token = NULL;
	*event_fd = -1;
	if (!r) return -ENODEV;
	if (r->ops.try_ready) {
		const int quick = r->ops.try_ready(fd);
		if (quick == 0 || (quick < 0 && quick != -EAGAIN)) return quick;     /* ready at once, or refused: no relay round trip */
	}
	struct job *j = calloc(1, sizeof(*j));
	if (!j) return -ENOMEM;
	int pair[2];
	j->dupfd = fcntl(fd, F_DUPFD_CLOEXEC, 3);
	if (j->dupfd < 0) { const int e = errno; free(j); return -e; }
	if (socketpair(AF_UNIX, SOCK_STREAM, 0, pair)) { const int e = errno; close(j->dupfd); free(j); return -e; }
	if (fcntl(pair[0], F_SETFL, O_NONBLOCK) || fcntl(pair[0], F_SETFD, FD_CLOEXEC) || fcntl(pair[1], F_SETFD, FD_CLOEXEC)) {
		const int e = errno;
		close(pair[0]); close(pair[1]); close(j->dupfd); free(j);
		return -e;
	}
#ifdef SO_NOSIGPIPE
	{ int yes = 1; setsockopt(pair[1], SOL_SOCKET, SO_NOSIGPIPE, &yes, sizeof(yes)); }
#endif
	j->r = r;
	j->out_w = pair[1];
	j->gevt = -1;
	atomic_init(&j->refs, 2);
	pthread_mutex_lock(&r->mu);
	j->next = r->fresh;
	r->fresh = j;
	pthread_mutex_unlock(&r->mu);
	wake_relay(r);
	*token = j;
	*event_fd = pair[0];
	return 1;
}

void ps5_dmabuf_ready_cancel(void *token) {
	struct job *j = token;
	if (!j) return;
	atomic_store(&j->cancelled, true);
	wake_relay(j->r);
	job_unref(j);
}
