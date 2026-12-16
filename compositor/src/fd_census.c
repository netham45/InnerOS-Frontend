#include "fd_census.h"

#include <errno.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/un.h>
#include <unistd.h>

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

/* ---- D1: the fstat sweep ---- */
#define SWEEP_HEADER 12u        /* structsize, type, fd; the bucket name follows */
#define SWEEP_NAME 80u
#define SWEEP_SOCKET_BUCKETS 64u
#define SWEEP_MAX 65536u

unsigned fd_census_sweep_limit(long long nofile_soft, unsigned last_highest) {
	unsigned long long limit = 2ull * last_highest + 256u;
	if (limit > SWEEP_MAX) limit = SWEEP_MAX;
	if (nofile_soft >= 0 && (unsigned long long)nofile_soft < limit) limit = (unsigned long long)nofile_soft;
	return (unsigned)limit;
}

struct sock_bucket {
	char name[FD_CENSUS_PATH];
	unsigned count;
};

static void sock_name(int fd, char *name, size_t size) {
	struct sockaddr_storage address;
	socklen_t length = sizeof(address);
	name[0] = '\0';
	for (unsigned side = 0; side < 2 && !name[0]; side++) {
		length = sizeof(address);
		memset(&address, 0, sizeof(address));
		if ((side == 0 ? getsockname(fd, (struct sockaddr *)&address, &length) :
				getpeername(fd, (struct sockaddr *)&address, &length)) != 0)
			continue;
		if (address.ss_family == AF_UNIX) {
			const struct sockaddr_un *un = (const struct sockaddr_un *)&address;
			const size_t path_at = offsetof(struct sockaddr_un, sun_path);
			if (length > path_at && un->sun_path[0]) {
				size_t n = length - path_at;
				if (n > sizeof(un->sun_path)) n = sizeof(un->sun_path);
				if (n > size - 1) n = size - 1;
				size_t i = 0;
				while (i < n && un->sun_path[i]) { name[i] = un->sun_path[i]; i++; }
				name[i] = '\0';
			}
		}
	}
	if (!name[0]) {
		length = sizeof(address);
		const int family = getsockname(fd, (struct sockaddr *)&address, &length) == 0 ? address.ss_family : -1;
		snprintf(name, size, family == AF_UNIX ? "unix-unnamed" : family == AF_INET ? "inet" : family == AF_INET6 ? "inet6" : "unnamed");
	}
}

int fd_census_sweep(struct fd_census *out, unsigned limit, unsigned *highest) {
	static const struct fd_census_layout layout = {.type_off = 4, .fd_off = 8, .path_off = SWEEP_HEADER, .path_max = SWEEP_NAME};
	struct sock_bucket buckets[SWEEP_SOCKET_BUCKETS];
	unsigned buckets_used = 0, high = 0;
	unsigned char *records = NULL;
	size_t size = 0, capacity = 0;
	int error = 0;
	if (limit > SWEEP_MAX) limit = SWEEP_MAX;
	for (unsigned fd = 0; fd < limit && !error; fd++) {
		struct stat st;
		if (fstat((int)fd, &st) != 0) continue;
		high = fd + 1;
		int type = 255;
		char name[SWEEP_NAME];
		name[0] = '\0';
		const mode_t mode = st.st_mode;
		if (S_ISSOCK(mode)) {
			type = FD_KF_SOCKET;
			char bucket[FD_CENSUS_PATH];
			sock_name((int)fd, bucket, sizeof(bucket));
			unsigned i = 0;
			while (i < buckets_used && strcmp(buckets[i].name, bucket) != 0) i++;
			if (i == buckets_used && buckets_used < SWEEP_SOCKET_BUCKETS) {
				snprintf(buckets[i].name, sizeof(buckets[i].name), "%s", bucket);
				buckets[i].count = 0;
				buckets_used++;
			}
			if (i < buckets_used) buckets[i].count++;
		} else if (S_ISFIFO(mode)) {
			type = FD_KF_PIPE;
		} else if (S_ISCHR(mode) || S_ISBLK(mode)) {
			type = FD_KF_VNODE;
			snprintf(name, sizeof(name), "rdev:%llx", (unsigned long long)st.st_rdev);
		} else if (S_ISREG(mode) || S_ISDIR(mode) || S_ISLNK(mode)) {
			type = FD_KF_VNODE;
			snprintf(name, sizeof(name), "ino:%llx:%llu", (unsigned long long)st.st_dev, (unsigned long long)st.st_ino);
		} else if ((mode & ~(mode_t)07777) == 0) {
			type = FD_KF_KQUEUE;
		}
		size_t record = SWEEP_HEADER + strlen(name) + 1;
		record = (record + 7) & ~(size_t)7;
		if (size + record > capacity) {
			const size_t grown = capacity ? capacity * 2 : 4096;
			unsigned char *bigger = realloc(records, grown > size + record ? grown : size + record);
			if (!bigger) { error = ENOMEM; break; }
			records = bigger;
			capacity = grown > size + record ? grown : size + record;
		}
		unsigned char *at = records + size;
		memset(at, 0, record);
		const int structsize = (int)record, fd_value = (int)fd;
		memcpy(at, &structsize, sizeof(structsize));
		memcpy(at + layout.type_off, &type, sizeof(type));
		memcpy(at + layout.fd_off, &fd_value, sizeof(fd_value));
		memcpy(at + SWEEP_HEADER, name, strlen(name));
		size += record;
	}
	if (!error) error = fd_census_parse(records ? records : (const void *)"", size, &layout, out);
	free(records);
	if (highest) *highest = high;
	if (error) return error;
	out->sock_paths = buckets_used;
	for (unsigned i = 0; i < buckets_used; i++) {
		unsigned rank = out->sock_top_n;
		while (rank > 0 && (out->sock_top[rank - 1].count < buckets[i].count ||
				(out->sock_top[rank - 1].count == buckets[i].count && strcmp(out->sock_top[rank - 1].path, buckets[i].name) > 0)))
			rank--;
		if (rank >= FD_CENSUS_TOP) continue;
		const unsigned last = out->sock_top_n < FD_CENSUS_TOP ? out->sock_top_n : FD_CENSUS_TOP - 1;
		for (unsigned j = last; j > rank; j--) out->sock_top[j] = out->sock_top[j - 1];
		out->sock_top[rank].count = buckets[i].count;
		keep_path(out->sock_top[rank].path, buckets[i].name, strlen(buckets[i].name));
		if (out->sock_top_n < FD_CENSUS_TOP) out->sock_top_n++;
	}
	return 0;
}

size_t fd_census_format_sweep(char *out, size_t cap, const char *prefix, unsigned limit, unsigned highest, const struct fd_census *census) {
	if (!cap) return 0;
	return formatted_length(snprintf(out, cap, "%s own-fds via=fstat limit=%u highest=%u sock_paths=%u (no vnode paths: bucketed by device/inode, sockets by listener path)",
			prefix, limit, highest, census->sock_paths), cap);
}

size_t fd_census_format_sock_top(char *out, size_t cap, const char *prefix, const struct fd_census *census, unsigned rank) {
	if (!cap) return 0;
	if (rank >= census->sock_top_n) {
		out[0] = '\0';
		return 0;
	}
	return formatted_length(snprintf(out, cap, "%s own-fds sock-top rank=%u count=%u path=%s",
			prefix, rank + 1, census->sock_top[rank].count, census->sock_top[rank].path), cap);
}
