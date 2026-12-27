/* The manager's requests to run a program in Linux, over the real socket, with a Linux made of two functions. */
#include "../src/guest_run.h"

#include <assert.h>
#include <errno.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <time.h>
#include <unistd.h>

static char seen[256];
static size_t seen_len;
static unsigned seen_argc;
static int spawn_result = 7;
static atomic_int waits, ends_after = 3;

static int fake_spawn(const char *argv, size_t len, unsigned argc) {
	assert(len <= sizeof(seen));
	memcpy(seen, argv, len);
	seen_len = len;
	seen_argc = argc;
	atomic_store(&waits, 0);
	return spawn_result;
}

static int fake_wait(int pid, int *status) {
	assert(pid == 7);
	if (atomic_fetch_add(&waits, 1) + 1 < atomic_load(&ends_after))
		return 0;
	*status = 10 << 8;
	return 1;
}

static char dir[] = "/tmp/guest-run.XXXXXX";

static int dial(void) {
	struct sockaddr_un at = { .sun_family = AF_UNIX };
	snprintf(at.sun_path, sizeof(at.sun_path), "%s/guest-run", dir);
	int fd = socket(AF_UNIX, SOCK_STREAM, 0);
	assert(fd >= 0 && !connect(fd, (struct sockaddr *)&at, sizeof(at)));
	return fd;
}

static int request(uint32_t len, uint32_t argc, const char *text, size_t bytes) {
	int fd = dial();
	const uint32_t head[2] = { len, argc };
	assert(write(fd, head, sizeof(head)) == sizeof(head) && write(fd, text, bytes) == (ssize_t)bytes);
	return fd;
}

static ssize_t reply(int fd, int32_t out[2]) {
	ssize_t n = recv(fd, out, 2 * sizeof(*out), MSG_WAITALL);
	close(fd);
	return n;
}

int main(void) {
	static const char argv[] = "/bin/sh\0-c\0exit 10\0";
	const struct ps5wl_guest_run_ops ops = { .spawn = fake_spawn, .wait = fake_wait };
	const size_t len = sizeof(argv) - 1;
	int32_t out[2];
	assert(mkdtemp(dir) && !ps5wl_guest_run_start(dir, &ops) && !ps5wl_guest_run_start(dir, &ops));

	assert(reply(request(len, 3, argv, len), out) == 8 && !out[0] && out[1] == 10 << 8);
	assert(seen_len == len && seen_argc == 3 && !memcmp(seen, argv, len) && atomic_load(&waits) == 3);

	/* A count that isn't the strings' and a string without an end never reach Linux. */
	seen_argc = 0;
	assert(reply(request(len, 4, argv, len), out) == 8 && out[0] == EINVAL);
	assert(reply(request(len - 1, 3, argv, len - 1), out) == 8 && out[0] == EINVAL);
	assert(reply(request(UINT32_MAX, 3, argv, 0), out) == 0 && !seen_argc);

	spawn_result = -ENXIO;
	assert(reply(request(len, 3, argv, len), out) == 8 && out[0] == ENXIO);
	spawn_result = 7;

	/* Whoever hangs up makes room for the next one, and a program that never ends doesn't hold up the stop. */
	atomic_store(&ends_after, 1 << 30);
	close(request(len, 3, argv, len));
	int fd = request(len, 3, argv, len);
	for (unsigned i = 0; i < 100 && atomic_load(&waits) < 2; i++)
		nanosleep(&(struct timespec){ .tv_nsec = 20000000 }, NULL);
	assert(atomic_load(&waits) >= 2);
	ps5wl_guest_run_cancel();
	ps5wl_guest_run_stop();
	ps5wl_guest_run_stop();
	assert(reply(fd, out) == 0);

	atomic_store(&ends_after, 1);
	assert(!ps5wl_guest_run_start(dir, &ops));
	assert(reply(request(len, 3, argv, len), out) == 8 && out[1] == 10 << 8);
	ps5wl_guest_run_stop();
	assert(!rmdir(dir));
	puts("guest-run: PASS");
	return 0;
}
