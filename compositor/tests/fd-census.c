/* fd_census.c against synthetic kern.proc.filedesc buffers (the FreeBSD struct kinfo_file record layout: kf_structsize, kf_type, kf_fd, ... kf_path at 0x170). */
#include "../src/fd_census.h"

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>

static int failures;
#define CHECK(cond) do { if (!(cond)) { fprintf(stderr, "FAIL %s (line %d)\n", #cond, __LINE__); failures++; } } while (0)

static const struct fd_census_layout layout = {.type_off = 4, .fd_off = 8, .path_off = 0x170, .path_max = 1024};

struct buffer {
	unsigned char *data;
	size_t size, capacity;
};

/* The kernel packs records: structsize is the path offset plus the path and its NUL, rounded up to 8. */
static void add(struct buffer *b, int type, int fd, const char *path) {
	const size_t path_length = path ? strlen(path) : 0;
	size_t record = layout.path_off + path_length + 1;
	record = (record + 7) & ~(size_t)7;
	if (b->size + record > b->capacity) {
		b->capacity = (b->size + record) * 2;
		b->data = realloc(b->data, b->capacity);
	}
	unsigned char *at = b->data + b->size;
	memset(at, 0, record);
	const int structsize = (int)record;
	memcpy(at, &structsize, sizeof(structsize));
	memcpy(at + layout.type_off, &type, sizeof(type));
	memcpy(at + layout.fd_off, &fd, sizeof(fd));
	if (path) memcpy(at + layout.path_off, path, path_length);
	b->size += record;
}

static void many(struct buffer *b, int type, int first_fd, unsigned count, const char *path) {
	for (unsigned i = 0; i < count; i++) add(b, type, first_fd + (int)i, path);
}

static void mixed(void) {
	struct buffer b = {0};
	int fd = 0;
	many(&b, FD_KF_VNODE, fd, 3, "/data/b"); fd += 3;
	many(&b, FD_KF_VNODE, fd, 3, "/data/a"); fd += 3;
	many(&b, FD_KF_VNODE, fd, 1, "/tmp/with space=eq"); fd += 1;
	many(&b, FD_KF_VNODE, fd, 1, NULL); fd += 1;           /* no path: unlinked, or not in the name cache */
	many(&b, FD_KF_SOCKET, fd, 4, NULL); fd += 4;
	many(&b, FD_KF_PIPE, fd, 1, NULL); fd += 1;
	many(&b, FD_KF_FIFO, fd, 1, NULL); fd += 1;
	many(&b, FD_KF_KQUEUE, fd, 2, NULL); fd += 2;
	many(&b, FD_KF_SHM, fd, 1, NULL); fd += 1;
	many(&b, 12, fd, 1, NULL); fd += 1;                      /* KF_TYPE_DEV */
	many(&b, 255, fd, 1, NULL); fd += 1;                     /* KF_TYPE_UNKNOWN */
	add(&b, FD_KF_VNODE, -1, "/");                           /* cwd */
	add(&b, FD_KF_VNODE, -2, "/");                           /* root */
	add(&b, FD_KF_VNODE, -5, "/data/inneros/compositor");    /* text */
	struct fd_census c;
	CHECK(fd_census_parse(b.data, b.size, &layout, &c) == 0);
	CHECK(c.total == 19 && c.special == 3);
	CHECK(c.kind[FD_CENSUS_VNODE] == 8 && c.kind[FD_CENSUS_SOCKET] == 4 && c.kind[FD_CENSUS_PIPE] == 2);
	CHECK(c.kind[FD_CENSUS_KQUEUE] == 2 && c.kind[FD_CENSUS_SHM] == 1 && c.kind[FD_CENSUS_OTHER] == 2);
	unsigned sum = 0;
	for (unsigned k = 0; k < FD_CENSUS_KINDS; k++) sum += c.kind[k];
	CHECK(sum == c.total);
	CHECK(c.vnode_paths == 4);
	CHECK(c.top_n == 4);
	CHECK(c.top[0].count == 3 && strcmp(c.top[0].path, "/data/a") == 0);   /* a tie keeps path order */
	CHECK(c.top[1].count == 3 && strcmp(c.top[1].path, "/data/b") == 0);
	CHECK(c.top[2].count == 1 && strcmp(c.top[2].path, "-") == 0);         /* "" < "/tmp..." */
	CHECK(c.top[3].count == 1 && strcmp(c.top[3].path, "/tmp/with_space_eq") == 0);
	char line[512];
	size_t n = fd_census_format_summary(line, sizeof(line), "host-memory:", &c, 4096);
	CHECK(strcmp(line, "host-memory: own-fds status=0 total=19 vnode=8 socket=4 pipe=2 kqueue=2 shm=1 other=2 special=3 vnode_paths=4 nofile_soft=4096") == 0);
	CHECK(n == strlen(line));
	n = fd_census_format_top(line, sizeof(line), "host-memory:", &c, 0);
	CHECK(strcmp(line, "host-memory: own-fds vnode-top rank=1 count=3 path=/data/a") == 0 && n == strlen(line));
	fd_census_format_top(line, sizeof(line), "manager:", &c, 3);
	CHECK(strcmp(line, "manager: own-fds vnode-top rank=4 count=1 path=/tmp/with_space_eq") == 0);
	CHECK(fd_census_format_top(line, sizeof(line), "manager:", &c, 4) == 0 && line[0] == '\0');
	fd_census_format_summary(line, sizeof(line), "manager:", &c, -1);
	CHECK(strstr(line, " nofile_soft=-1") != NULL);
	free(b.data);
}

static void top_five(void) {
	struct buffer b = {0};
	int fd = 0;
	static const struct { const char *path; unsigned count; } files[] = {
		{"/f/g", 2}, {"/f/a", 7}, {"/f/e", 2}, {"/f/c", 9}, {"/f/d", 1}, {"/f/b", 5}, {"/f/f", 3}, {"/f/h", 2}};
	for (unsigned i = 0; i < sizeof(files) / sizeof(*files); i++) { many(&b, FD_KF_VNODE, fd, files[i].count, files[i].path); fd += (int)files[i].count; }
	struct fd_census c;
	CHECK(fd_census_parse(b.data, b.size, &layout, &c) == 0);
	CHECK(c.total == 31 && c.vnode_paths == 8 && c.top_n == FD_CENSUS_TOP);
	static const char *const want[FD_CENSUS_TOP] = {"/f/c", "/f/a", "/f/b", "/f/f", "/f/e"};   /* 9 7 5 3 2: of the three 2s the first path is kept */
	static const unsigned count[FD_CENSUS_TOP] = {9, 7, 5, 3, 2};
	for (unsigned i = 0; i < FD_CENSUS_TOP; i++) CHECK(c.top[i].count == count[i] && strcmp(c.top[i].path, want[i]) == 0);
	free(b.data);
}

static void empty_and_special_only(void) {
	struct fd_census c;
	CHECK(fd_census_parse("", 0, &layout, &c) == 0);
	CHECK(c.total == 0 && c.top_n == 0 && c.vnode_paths == 0);
	char line[256];
	fd_census_format_summary(line, sizeof(line), "host-memory:", &c, 0);
	CHECK(strstr(line, "total=0 ") != NULL && strstr(line, "vnode_paths=0 nofile_soft=0") != NULL);
	struct buffer b = {0};
	add(&b, FD_KF_VNODE, -1, "/");
	CHECK(fd_census_parse(b.data, b.size, &layout, &c) == 0 && c.total == 0 && c.special == 1 && c.top_n == 0);
	free(b.data);
}

static void paths(void) {
	struct buffer b = {0};
	char longest[600];
	memset(longest, 'x', sizeof(longest) - 1);
	longest[0] = '/';
	longest[sizeof(longest) - 1] = '\0';
	add(&b, FD_KF_VNODE, 0, longest);
	add(&b, FD_KF_VNODE, 1, "/tab\tname");
	struct fd_census c;
	CHECK(fd_census_parse(b.data, b.size, &layout, &c) == 0 && c.vnode_paths == 2);
	CHECK(strcmp(c.top[0].path, "/tab_name") == 0);                                       /* control bytes read '_' ; "/t" sorts before "/x" */
	CHECK(strlen(c.top[1].path) == FD_CENSUS_PATH - 1 && c.top[1].path[0] == '/' && c.top[1].path[1] == 'x');
	free(b.data);
	/* A path that fills the whole record has no NUL: the walk stays inside the record and kf_path's declared size. */
	struct fd_census_layout small = {.type_off = 4, .fd_off = 8, .path_off = 16, .path_max = 4};
	unsigned char raw[24];
	memset(raw, 'q', sizeof(raw));
	const int size = sizeof(raw), type = FD_KF_VNODE, fd = 3;
	memcpy(raw, &size, 4); memcpy(raw + 4, &type, 4); memcpy(raw + 8, &fd, 4);
	CHECK(fd_census_parse(raw, sizeof(raw), &small, &c) == 0 && c.top_n == 1 && strcmp(c.top[0].path, "qqqq") == 0);
	small.path_max = 64;
	CHECK(fd_census_parse(raw, sizeof(raw), &small, &c) == 0 && strcmp(c.top[0].path, "qqqqqqqq") == 0);   /* bounded by the record, not by path_max */
}

static void malformed(void) {
	struct buffer b = {0};
	add(&b, FD_KF_SOCKET, 0, NULL);
	add(&b, FD_KF_SOCKET, 1, NULL);
	struct fd_census c;
	CHECK(fd_census_parse(b.data, b.size, &layout, &c) == 0 && c.total == 2);
	CHECK(fd_census_parse(b.data, b.size - 8, &layout, &c) == EPROTO && c.total == 0);   /* the last record runs past the buffer */
	CHECK(fd_census_parse(b.data, b.size - (b.size / 2) + 3, &layout, &c) == EPROTO);
	CHECK(fd_census_parse(b.data, 5, &layout, &c) == EPROTO);                            /* a partial header */
	int zero = 0;
	memcpy(b.data, &zero, sizeof(zero));
	CHECK(fd_census_parse(b.data, b.size, &layout, &c) == EPROTO);                       /* a zero-length record must not loop */
	int tiny = 8;
	memcpy(b.data, &tiny, sizeof(tiny));
	CHECK(fd_census_parse(b.data, b.size, &layout, &c) == EPROTO);                       /* shorter than kf_fd */
	int negative = -1;
	memcpy(b.data, &negative, sizeof(negative));
	CHECK(fd_census_parse(b.data, b.size, &layout, &c) == EPROTO);
	free(b.data);
	char line[128];
	fd_census_format_failure(line, sizeof(line), "host-memory:", ENOMEM, 123456);
	CHECK(strcmp(line, "host-memory: own-fds status=12 required=123456") == 0);
}

static void truncation_and_scale(void) {
	char line[40];
	struct fd_census c = {.total = 4096};
	const size_t n = fd_census_format_summary(line, sizeof(line), "host-memory:", &c, 1 << 20);
	CHECK(n == sizeof(line) - 1 && strlen(line) == n);
	CHECK(fd_census_format_summary(line, 0, "x", &c, 0) == 0);
	struct buffer b = {0};
	char path[32];
	for (int i = 0; i < 6000; i++) {
		snprintf(path, sizeof(path), "/data/p%d", i % 300);
		add(&b, i % 7 ? FD_KF_VNODE : FD_KF_SOCKET, i, i % 7 ? path : NULL);
	}
	CHECK(fd_census_parse(b.data, b.size, &layout, &c) == 0 && c.total == 6000 && c.kind[FD_CENSUS_SOCKET] == 858);
	CHECK(c.kind[FD_CENSUS_VNODE] == 5142 && c.vnode_paths == 300 && c.top_n == FD_CENSUS_TOP);
	for (unsigned i = 1; i < c.top_n; i++) CHECK(c.top[i - 1].count >= c.top[i].count);
	free(b.data);
}

/* D1: the fstat sweep on this process's real descriptors: a regular file, a pipe pair, a listener bound to a path, two connections to it (client side
 * buckets by peer path) and a socketpair (unnamed). */
static void sweep(void) {
	char dir[] = "./fd-census-sweep-XXXXXX";
	CHECK(mkdtemp(dir) != NULL);
	char sock_path[96];
	CHECK(snprintf(sock_path, sizeof(sock_path), "%s/listen", dir) < (int)sizeof(sock_path));
	struct fd_census before;
	unsigned high = 0;
	CHECK(fd_census_sweep(&before, 1024, &high) == 0 && high >= 3);
	int file = open("/dev/null", O_RDONLY), pipes[2], pair[2];
	CHECK(file >= 0 && pipe(pipes) == 0 && socketpair(AF_UNIX, SOCK_STREAM, 0, pair) == 0);
	int listener = socket(AF_UNIX, SOCK_STREAM, 0);
	struct sockaddr_un address = {.sun_family = AF_UNIX};
	snprintf(address.sun_path, sizeof(address.sun_path), "%s", sock_path);
	CHECK(listener >= 0 && bind(listener, (struct sockaddr *)&address, sizeof(address)) == 0 && listen(listener, 4) == 0);
	int clients[2], accepted[2];
	for (int i = 0; i < 2; i++) {
		clients[i] = socket(AF_UNIX, SOCK_STREAM, 0);
		CHECK(clients[i] >= 0 && connect(clients[i], (struct sockaddr *)&address, sizeof(address)) == 0);
		accepted[i] = accept(listener, NULL, NULL);
		CHECK(accepted[i] >= 0);
	}
	struct fd_census after;
	CHECK(fd_census_sweep(&after, fd_census_sweep_limit(-1, high), &high) == 0);
	CHECK(after.total >= before.total + 1 + 2 + 2 + 1 + 4);
	CHECK(after.kind[FD_CENSUS_PIPE] >= before.kind[FD_CENSUS_PIPE] + 2);
	CHECK(after.kind[FD_CENSUS_SOCKET] >= before.kind[FD_CENSUS_SOCKET] + 1 + 2 + 2 + 2);
	/* the listener, both accepted ends and both clients share one bucket: 5 (the accepted ends carry the listener's own path on FreeBSD, the peer path elsewhere) */
	CHECK(after.sock_top_n >= 1 && after.sock_top[0].count >= 3 && strstr(after.sock_top[0].path, "/listen") != NULL);
	char line[256];
	CHECK(fd_census_format_sweep(line, sizeof(line), "host-memory:", 1024, high, &after) > 0 && strstr(line, "via=fstat") != NULL);
	CHECK(fd_census_format_sock_top(line, sizeof(line), "host-memory:", &after, 0) > 0 && strstr(line, "sock-top rank=1") != NULL);
	CHECK(fd_census_format_sock_top(line, sizeof(line), "host-memory:", &after, FD_CENSUS_TOP) == 0);
	CHECK(fd_census_sweep_limit(100, 5000) == 100 && fd_census_sweep_limit(-1, 10) == 276 && fd_census_sweep_limit(-1, 1u << 30) == 65536);
	for (int i = 0; i < 2; i++) { close(clients[i]); close(accepted[i]); }
	close(listener); close(pair[0]); close(pair[1]); close(pipes[0]); close(pipes[1]); close(file);
	unlink(sock_path);
	rmdir(dir);
}

int main(void) {
	mixed();
	top_five();
	empty_and_special_only();
	paths();
	malformed();
	truncation_and_scale();
	sweep();
	if (failures) {
		fprintf(stderr, "fd-census: %d failure(s)\n", failures);
		return 1;
	}
	puts("fd-census: all checks passed");
	return 0;
}
