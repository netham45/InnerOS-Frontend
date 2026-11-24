/* P-MEM host harness: make a client's ATTACH_RUNS look like the console's.
 *
 * The conformance Mesa client attaches every resource as ONE run of the guest-RAM file, so vrend always sees a one-segment iov; the
 * console's guest pages are scattered, so every in-place transfer there sees many segments (and vrend then repacks through a
 * temporary malloc'd buffer).  LD_PRELOAD this into the CLIENT: it rewrites each ATTACH_RUNS [id,1,0,1,off,len] into runs of
 * PMEM_RUN_KIB KiB (default 16) at the same offsets, sent as chunks of at most 128 runs (the wire's limit).
 * Only the client's write()/send() of the 8-byte header {7, 0x10A} and the 28-byte payload that follows are touched. */
#define _GNU_SOURCE
#include <dlfcn.h>
#include <errno.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

static ssize_t (*r_write)(int, const void *, size_t);
static ssize_t (*r_send)(int, const void *, size_t, int);
static ssize_t (*r_read)(int, void *, size_t);
static __thread int held_fd = -1;
static __thread uint32_t held_hdr[2];

static void init(void)
{
	if (r_write) return;
	r_write = dlsym(RTLD_NEXT, "write");
	r_send = dlsym(RTLD_NEXT, "send");
	r_read = dlsym(RTLD_NEXT, "read");
}

static int write_all(int fd, const void *p, size_t n)
{
	const char *c = p;
	while (n) {
		ssize_t w = r_write(fd, c, n);
		if (w < 0 && errno == EINTR) continue;
		if (w <= 0) return -1;
		c += w; n -= (size_t)w;
	}
	return 0;
}

static int read_all(int fd, void *p, size_t n)
{
	char *c = p;
	while (n) {
		ssize_t r = r_read(fd, c, n);
		if (r < 0 && errno == EINTR) continue;
		if (r <= 0) return -1;
		c += r; n -= (size_t)r;
	}
	return 0;
}

static ssize_t split_payload(int fd, const uint32_t *w, size_t len)
{
	uint64_t off = (uint64_t)w[4] | (uint64_t)w[5] << 32, bytes = w[6];
	uint64_t run = (uint64_t)(getenv("PMEM_RUN_KIB") ? atol(getenv("PMEM_RUN_KIB")) : 16) << 10;
	uint32_t total = (uint32_t)((bytes + run - 1) / run);
	if (total <= 1) {
		if (write_all(fd, held_hdr, 8) || write_all(fd, w, 28)) return -1;
		return (ssize_t)len;
	}
	uint32_t sent = 0, replies = 0;
	while (sent < total) {
		uint32_t n = total - sent > 128 ? 128 : total - sent;
		uint32_t msg[4 + 128 * 3], hdr[2] = { 4 + n * 3, 0x10A };
		msg[0] = w[0]; msg[1] = total; msg[2] = sent; msg[3] = n;
		for (uint32_t i = 0; i < n; i++) {
			uint64_t o = off + (uint64_t)(sent + i) * run, l = bytes - (uint64_t)(sent + i) * run;
			if (l > run) l = run;
			msg[4 + i * 3] = (uint32_t)o; msg[5 + i * 3] = (uint32_t)(o >> 32); msg[6 + i * 3] = (uint32_t)l;
		}
		if (write_all(fd, hdr, 8) || write_all(fd, msg, (4 + n * 3) * 4)) return -1;
		sent += n;
		replies++;
	}
	/* The client reads one reply; consume the others here (8-byte header + 4-byte status each). */
	for (uint32_t i = 0; i + 1 < replies; i++) {
		uint32_t r[3];
		if (read_all(fd, r, 12)) return -1;
		if (r[2]) { /* a refusal: pass it on as the one reply the client reads */
			for (uint32_t k = i + 1; k < replies; k++) read_all(fd, r, 12);
			/* push the refusal back is impossible; the client sees the last reply; harness runs treat any refusal as failure */
			return -1;
		}
	}
	return (ssize_t)len;
}

static ssize_t common(int fd, const void *buf, size_t len)
{
	init();
	if (held_fd == fd && len == 28) {
		held_fd = -1;
		return split_payload(fd, buf, len);
	}
	if (len == 8) {
		const uint32_t *h = buf;
		if (h[0] == 7 && h[1] == 0x10A) {
			held_fd = fd;
			memcpy(held_hdr, buf, 8);
			return 8;
		}
	}
	return -2;
}

ssize_t write(int fd, const void *buf, size_t len)
{
	ssize_t r = common(fd, buf, len);
	return r == -2 ? r_write(fd, buf, len) : r;
}

ssize_t send(int fd, const void *buf, size_t len, int flags)
{
	ssize_t r = common(fd, buf, len);
	return r == -2 ? r_send(fd, buf, len, flags) : r;
}
