/* The dmabuf ready watch without gpud's locks on the wlroots thread.
 *
 * wlroots (patch 0008) arms a watch for a pending linux-dmabuf commit: arm_ready(fd, &token, &event_fd) answers 0 (ready), a negative errno (refuse) or 1 with
 * an event fd on which it waits for a byte of value 1 (EOF without it: the producer was lost), and calls cancel_ready(token) once on completion or
 * abandonment.  gpud's own answer (ps5wl_gpud_resource_ready_v1) takes idle_lock, fstat()s, mallocs and makes a socketpair per parked commit, and idle_lock is
 * held by gpud's retire threads, so the wlroots thread could wait behind them.
 *
 * Here the wlroots thread only dup()s the fd and makes a socketpair (no gpud lock), always answers 1 with the socketpair's read end, and hands the job to a
 * relay thread.  The relay calls gpud, then forwards gpud's answer as the byte (or its absence) onto the socketpair; pending jobs are multiplexed on one
 * poll.  The wire contract with wlroots is unchanged; the price is one relay round trip for a resource that is already idle.
 * Host-tested by compositor/tests/dmabuf-ready-host.c (the gpud calls are ops). */
#ifndef PS5WL_DMABUF_READY_H
#define PS5WL_DMABUF_READY_H

struct ps5_dmabuf_ready;

struct ps5_dmabuf_ready_ops {
	/* ps5wl_gpud_resource_ready_v1 / ps5wl_gpud_resource_ready_cancel_v1; called on the relay thread */
	int (*arm)(int fd, void **watch, int *event_fd);
	void (*cancel)(void *watch);
	/* ps5wl_gpud_resource_ready_try_v1, called inline on the wlroots thread (optional): 0 ready -> answered at once, no thread involved; another negative errno
	 * except -EAGAIN: refused at once; 1 (a producer is pending) or -EAGAIN (gpud's lock is busy): the relay answers, so this thread never waits for it. */
	int (*try_ready)(int fd);
};

struct ps5_dmabuf_ready *ps5_dmabuf_ready_create(const struct ps5_dmabuf_ready_ops *ops);
void ps5_dmabuf_ready_destroy(struct ps5_dmabuf_ready *r);       /* after every cancel_ready: wlroots' surfaces are gone */
/* wlroots' hooks; the instance is passed through the one global below (the hooks carry no context) */
void ps5_dmabuf_ready_set_default(struct ps5_dmabuf_ready *r);
int ps5_dmabuf_ready_arm(int fd, void **token, int *event_fd);
void ps5_dmabuf_ready_cancel(void *token);

#endif
