#include "fd_census.h"

#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

struct vnode_path {
	const char *p;
	size_t n;
};

static int compare_vnode_path(const void *left, const void *right) {
	const struct vnode_path *a = left, *b = right;
	const size_t shorter = a->n < b->n ? a->n : b->n;
	const int order = shorter ? memcmp(a->p, b->p, shorter) : 0;
	return order ? order : (a->n > b->n) - (a->n < b->n);
}

static unsigned census_kind(int type) {
	switch (type) {
	case FD_KF_VNODE: return FD_CENSUS_VNODE;
	case FD_KF_SOCKET: return FD_CENSUS_SOCKET;
	case FD_KF_PIPE:
	case FD_KF_FIFO: return FD_CENSUS_PIPE;
	case FD_KF_KQUEUE: return FD_CENSUS_KQUEUE;
	case FD_KF_SHM: return FD_CENSUS_SHM;
	default: return FD_CENSUS_OTHER;
	}
}

static void keep_path(char *to, const char *from, size_t n) {
	if (n == 0) {
		to[0] = '-', to[1] = '\0';
		return;
	}
	if (n > FD_CENSUS_PATH - 1) n = FD_CENSUS_PATH - 1;
	for (size_t i = 0; i < n; i++) {
		const unsigned char c = (unsigned char)from[i];
		to[i] = c <= 0x20 || c == 0x7f || c == '=' ? '_' : (char)c;
	}
	to[n] = '\0';
}

int fd_census_parse(const void *buf, size_t size, const struct fd_census_layout *layout, struct fd_census *out) {
	memset(out, 0, sizeof(*out));
	size_t header = layout->type_off > layout->fd_off ? layout->type_off : layout->fd_off;
	header += sizeof(int);
	if (header < sizeof(int)) header = sizeof(int);
	const unsigned char *bytes = buf;
	struct vnode_path *paths = NULL;
	size_t count = 0, capacity = 0, offset = 0;
	int error = 0;
	while (offset < size) {
		int structsize, type, fd;
		if (size - offset < header) { error = EPROTO; break; }
		memcpy(&structsize, bytes + offset, sizeof(structsize));
		if (structsize < 0 || (size_t)structsize < header || (size_t)structsize > size - offset) { error = EPROTO; break; }
		const unsigned char *record = bytes + offset;
		offset += (size_t)structsize;
		memcpy(&type, record + layout->type_off, sizeof(type));
		memcpy(&fd, record + layout->fd_off, sizeof(fd));
		if (fd < 0) {
			out->special++;
			continue;
		}
		const unsigned kind = census_kind(type);
		out->total++;
		out->kind[kind]++;
		if (kind != FD_CENSUS_VNODE) continue;
		const size_t room = (size_t)structsize > layout->path_off ? (size_t)structsize - layout->path_off : 0;
		const char *path = (const char *)record + layout->path_off;
		size_t length = 0;
		const size_t limit = room < layout->path_max ? room : layout->path_max;
		while (length < limit && path[length]) length++;
		if (count == capacity) {
			const size_t grown = capacity ? capacity * 2 : 64;
			struct vnode_path *bigger = realloc(paths, grown * sizeof(*paths));
			if (!bigger) { error = ENOMEM; break; }
			paths = bigger;
			capacity = grown;
		}
		paths[count].p = path;
		paths[count].n = length;
		count++;
	}
	if (!error) {
		if (count) qsort(paths, count, sizeof(*paths), compare_vnode_path);
		for (size_t i = 0; i < count;) {
			size_t end = i + 1;
			while (end < count && compare_vnode_path(&paths[i], &paths[end]) == 0) end++;
			const unsigned run = (unsigned)(end - i);
			out->vnode_paths++;
			/* Ascending path order: a later path displaces an earlier one only with a strictly larger count. */
			unsigned rank = out->top_n;
			while (rank > 0 && out->top[rank - 1].count < run) rank--;
			if (rank < FD_CENSUS_TOP) {
				const unsigned last = out->top_n < FD_CENSUS_TOP ? out->top_n : FD_CENSUS_TOP - 1;
				for (unsigned j = last; j > rank; j--) out->top[j] = out->top[j - 1];
				out->top[rank].count = run;
				keep_path(out->top[rank].path, paths[i].p, paths[i].n);
				if (out->top_n < FD_CENSUS_TOP) out->top_n++;
			}
			i = end;
		}
	}
	free(paths);
	if (error) memset(out, 0, sizeof(*out));
	return error;
}

static size_t formatted_length(int written, size_t cap) {
	if (written < 0) return 0;
	return (size_t)written < cap ? (size_t)written : cap - 1;
}

size_t fd_census_format_summary(char *out, size_t cap, const char *prefix, const struct fd_census *census, long long nofile_soft) {
	if (!cap) return 0;
	return formatted_length(snprintf(out, cap,
			"%s own-fds status=0 total=%u vnode=%u socket=%u pipe=%u kqueue=%u shm=%u other=%u special=%u vnode_paths=%u nofile_soft=%lld",
			prefix, census->total, census->kind[FD_CENSUS_VNODE], census->kind[FD_CENSUS_SOCKET], census->kind[FD_CENSUS_PIPE],
			census->kind[FD_CENSUS_KQUEUE], census->kind[FD_CENSUS_SHM], census->kind[FD_CENSUS_OTHER], census->special,
			census->vnode_paths, nofile_soft), cap);
}

size_t fd_census_format_top(char *out, size_t cap, const char *prefix, const struct fd_census *census, unsigned rank) {
	if (!cap) return 0;
	if (rank >= census->top_n) {
		out[0] = '\0';
		return 0;
	}
	return formatted_length(snprintf(out, cap, "%s own-fds vnode-top rank=%u count=%u path=%s",
			prefix, rank + 1, census->top[rank].count, census->top[rank].path), cap);
}

size_t fd_census_format_failure(char *out, size_t cap, const char *prefix, int status, size_t required) {
	if (!cap) return 0;
	return formatted_length(snprintf(out, cap, "%s own-fds status=%d required=%zu", prefix, status, required), cap);
}
