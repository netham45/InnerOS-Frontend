/* SPDX-License-Identifier: GPL-3.0-or-later */
/* ps5wl_bfs_write_all: no write call on a fresh file crosses a 64 KiB boundary, for a large buffer, an unaligned start and O_APPEND.
 * Build: cc -I.. bfs-write.c -o bfs-write && ./bfs-write /tmp/dir */
#include "bfs_write.h"
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/syscall.h>

static struct { uint64_t off, len; } calls[4096];
static size_t ncalls;

ssize_t write(int fd, const void *b, size_t n)
{
	int flags = fcntl(fd, F_GETFL);
	off_t pos = syscall(SYS_lseek, fd, 0, flags & O_APPEND ? SEEK_END : SEEK_CUR);
	struct stat st;
	if (pos >= 0 && !fstat(fd, &st) && S_ISREG(st.st_mode)) { calls[ncalls].off = (uint64_t)pos; calls[ncalls++].len = n; }
	return syscall(SYS_write, fd, b, n);
}

static void check(uint64_t at, uint64_t total)
{
	uint64_t next = at;
	for (size_t i = 0; i < ncalls; ++i) {
		assert(calls[i].len && calls[i].off / PS5WL_BFS_BLOCK == (calls[i].off + calls[i].len - 1) / PS5WL_BFS_BLOCK);
		assert(calls[i].off == next);
		next += calls[i].len;
	}
	assert(next == at + total);
	ncalls = 0;
}

int main(int argc, char **argv)
{
	assert(argc == 2);
	char path[512];
	snprintf(path, sizeof(path), "%s/bfs-write.bin", argv[1]);
	size_t n = 3 * 1024 * 1024 + 99;
	unsigned char *b = malloc(n);
	assert(b);
	memset(b, 0x5a, n);
	int fd = open(path, O_WRONLY | O_CREAT | O_EXCL, 0600);
	assert(fd >= 0);
	assert(!ps5wl_bfs_write_all(fd, b, 100) && !ps5wl_bfs_write_all(fd, b, n));
	check(0, 100 + n);
	close(fd);
	fd = open(path, O_WRONLY | O_APPEND);
	assert(fd >= 0 && !ps5wl_bfs_write_all(fd, b, 200000));
	check(100 + n, 200000);
	close(fd);
	assert(!unlink(path));
	puts("ps5wl bfs_write ok");
	return 0;
}
