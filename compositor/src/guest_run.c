#include "guest_run.h"

#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <time.h>
#include <unistd.h>

#define REQUEST_MAX (64u * 1024u)
#define ARGS_MAX 64u
#define TICK_MS 200

static struct {
	pthread_mutex_t lock;
	pthread_t thread;
	bool running;
	_Atomic bool stop;
	int listener;
	struct sockaddr_un at;
	struct ps5wl_guest_run_ops ops;
} server = { .lock = PTHREAD_MUTEX_INITIALIZER, .listener = -1 };

/* The manager writes its request at once: one that takes longer than two seconds has gone. */
static bool read_all(int fd, void *data, size_t len) {
	char *at = data;
	for (unsigned ticks = 0; len && ticks < 2000 / TICK_MS && !atomic_load(&server.stop);) {
		struct pollfd ready = { .fd = fd, .events = POLLIN };
		int n = poll(&ready, 1, TICK_MS);
		if (n < 0 && errno != EINTR)
			return false;
		if (n <= 0) {
			ticks++;
			continue;
		}
		ssize_t got = read(fd, at, len);
		if (got < 0 && (errno == EINTR || errno == EAGAIN))
			continue;
		if (got <= 0)
			return false;
		at += got;
		len -= (size_t)got;
	}
	return !len;
}

static void answer(int fd, int error, int status) {
	const int32_t reply[2] = { error, status };
	(void)send(fd, reply, sizeof(reply), MSG_NOSIGNAL);
}

static void serve(int fd) {
	uint32_t head[2];
	if (!read_all(fd, head, sizeof(head)) || !head[0] || head[0] > REQUEST_MAX || !head[1] || head[1] > ARGS_MAX)
		return;
	char *argv = malloc(head[0]);
	if (!argv || !read_all(fd, argv, head[0])) {
		free(argv);
		return;
	}
	unsigned strings = 0;
	for (size_t i = 0; i < head[0]; i++)
		strings += !argv[i];
	const int pid = argv[head[0] - 1] || strings != head[1] ? -EINVAL : server.ops.spawn(argv, head[0], head[1]);
	free(argv);
	if (pid <= 0) {
		answer(fd, pid ? -pid : EIO, 0);
		return;
	}
	while (!atomic_load(&server.stop)) {
		int status = 0;
		const int rc = server.ops.wait(pid, &status);
		if (rc) {
			answer(fd, rc < 0 ? -rc : 0, status);
			return;
		}
		/* The manager says no more; what can still come from it is the end of the connection. */
		struct pollfd gone = { .fd = fd, .events = POLLIN };
		if (poll(&gone, 1, TICK_MS) > 0)
			return;
	}
}

static void *run(void *data) {
	(void)data;
	while (!atomic_load(&server.stop)) {
		struct pollfd ready = { .fd = server.listener, .events = POLLIN };
		if (poll(&ready, 1, TICK_MS) <= 0)
			continue;
		int fd = accept(server.listener, NULL, NULL);
		if (fd < 0) {
			/* A listener that has died is always ready: wait, rather than spin. */
			const struct timespec pause = { .tv_nsec = TICK_MS * 1000000L };
			nanosleep(&pause, NULL);
			continue;
		}
		(void)fcntl(fd, F_SETFD, FD_CLOEXEC);
		serve(fd);
		close(fd);
	}
	return NULL;
}

int ps5wl_guest_run_start(const char *dir, const struct ps5wl_guest_run_ops *ops) {
	int rc = 0;
	pthread_mutex_lock(&server.lock);
	if (server.running)
		goto done;
	server.at = (struct sockaddr_un){ .sun_family = AF_UNIX };
	if (snprintf(server.at.sun_path, sizeof(server.at.sun_path), "%s/guest-run", dir) >= (int)sizeof(server.at.sun_path)) {
		rc = -ENAMETOOLONG;
		goto done;
	}
	server.ops = *ops;
	atomic_store(&server.stop, false);
	server.listener = socket(AF_UNIX, SOCK_STREAM, 0);
	if (server.listener < 0) {
		rc = -errno;
		goto done;
	}
	(void)fcntl(server.listener, F_SETFD, FD_CLOEXEC);
	(void)unlink(server.at.sun_path);	/* of a session that was killed */
	if (bind(server.listener, (struct sockaddr *)&server.at, sizeof(server.at)) || listen(server.listener, 4))
		rc = -errno;
	else
		rc = -pthread_create(&server.thread, NULL, run, NULL);
	server.running = !rc;
	if (rc) {
		close(server.listener);
		server.listener = -1;
	}
done:
	pthread_mutex_unlock(&server.lock);
	return rc;
}

void ps5wl_guest_run_cancel(void) {
	atomic_store(&server.stop, true);
}

void ps5wl_guest_run_stop(void) {
	pthread_mutex_lock(&server.lock);
	if (server.running) {
		atomic_store(&server.stop, true);
		pthread_join(server.thread, NULL);
		close(server.listener);
		server.listener = -1;
		(void)unlink(server.at.sun_path);
		server.running = false;
	}
	pthread_mutex_unlock(&server.lock);
}
