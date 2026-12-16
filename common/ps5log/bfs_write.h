/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Sony BFS (the console's /user and /data file system): one write call that may hold an unallocated (hole) block and covers more
 * than one 64 KiB block maps the blocks without persisting the free bitmap. An unclean stop then leaves BFS inconsistent. A call
 * that can allocate must therefore stay inside one aligned 64 KiB block. Every writer of a new, extended or appended file uses this. */
#ifndef PS5WL_BFS_WRITE_H
#define PS5WL_BFS_WRITE_H
#include <errno.h>
#include <fcntl.h>
#include <stddef.h>
#include <stdint.h>
#include <unistd.h>

#define PS5WL_BFS_BLOCK UINT64_C(65536)

/* Write all of data at the descriptor's current position (the end for O_APPEND); no call crosses a block boundary. Returns 0, or -1
 * with errno set. A descriptor without a position (pipe, socket) is written whole. */
static inline int ps5wl_bfs_write_all(int fd, const void *data, size_t size)
{
	const unsigned char *p = data;
	int flags = size ? fcntl(fd, F_GETFL) : -1;
	off_t pos = size ? lseek(fd, 0, flags >= 0 && (flags & O_APPEND) ? SEEK_END : SEEK_CUR) : -1;
	while (size) {
		size_t chunk = size;
		if (pos >= 0) {
			uint64_t room = PS5WL_BFS_BLOCK - (uint64_t)pos % PS5WL_BFS_BLOCK;
			if (chunk > room) chunk = (size_t)room;
		}
		ssize_t n = write(fd, p, chunk);
		if (n < 0 && errno == EINTR) continue;
		if (n <= 0) { if (!n) errno = EIO; return -1; }
		p += n; size -= (size_t)n;
		if (pos >= 0) pos += n;
	}
	return 0;
}
#endif
