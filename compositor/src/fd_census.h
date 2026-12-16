/* The process's open descriptors by type, from the records of FreeBSD's kern.proc.filedesc (struct kinfo_file).  Parsing and formatting only: the sysctl is
 * made by the caller (session_ps5.c host_fd_census_sample), so the host tests feed this synthetic buffers.
 *
 * Log lines (one family per prefix; `host-memory:` from the compositor):
 *   <prefix> own-fds status=0 total=%u vnode=%u socket=%u pipe=%u kqueue=%u shm=%u other=%u special=%u vnode_paths=%u nofile_soft=%lld
 *   <prefix> own-fds vnode-top rank=%u count=%u path=%s          (one per rank, up to FD_CENSUS_TOP, most descriptors first)
 *   <prefix> own-fds status=%d required=%zu                      (the sysctl or the parse failed)
 * total counts descriptors (kf_fd >= 0) and equals the sum of the six kinds; special counts the process's cwd/root/jail/text/ctty vnode references (kf_fd < 0),
 * which hold no descriptor number.  nofile_soft is the RLIMIT_NOFILE soft limit (-1: unlimited). */
#ifndef PS5WL_FD_CENSUS_H
#define PS5WL_FD_CENSUS_H

#include <stddef.h>

enum fd_census_kind {
	FD_CENSUS_VNODE,   /* regular files, directories, devices (KF_TYPE_VNODE) */
	FD_CENSUS_SOCKET,
	FD_CENSUS_PIPE,    /* pipes and fifos */
	FD_CENSUS_KQUEUE,
	FD_CENSUS_SHM,
	FD_CENSUS_OTHER,
	FD_CENSUS_KINDS
};

#define FD_CENSUS_TOP 5
#define FD_CENSUS_PATH 120   /* bytes of a vnode path kept for the top lines, NUL included */

/* sys/user.h KF_TYPE_* (a stable FreeBSD ABI).  session_ps5.c static-asserts these against the SDK header. */
enum { FD_KF_VNODE = 1, FD_KF_SOCKET = 2, FD_KF_PIPE = 3, FD_KF_FIFO = 4, FD_KF_KQUEUE = 5, FD_KF_SHM = 8 };

/* Byte offsets inside one struct kinfo_file record.  kf_structsize is the first int of every record (the kernel's length of THAT record: records are packed, a
 * short path makes a short record), so the walk steps by it. */
struct fd_census_layout {
	size_t type_off;   /* offsetof(struct kinfo_file, kf_type), int */
	size_t fd_off;     /* offsetof(struct kinfo_file, kf_fd), int */
	size_t path_off;   /* offsetof(struct kinfo_file, kf_path) */
	size_t path_max;   /* sizeof kf_path */
};

struct fd_census_top {
	unsigned count;
	char path[FD_CENSUS_PATH];   /* spaces, control bytes and '=' read '_'; "-" when the kernel gave no path */
};

struct fd_census {
	unsigned total, special;
	unsigned kind[FD_CENSUS_KINDS];
	unsigned vnode_paths;                       /* distinct vnode paths (an unnamed vnode counts as one path) */
	unsigned top_n;
	struct fd_census_top top[FD_CENSUS_TOP];    /* by count, then by path */
	unsigned sock_paths, sock_top_n;            /* fstat sweep only: distinct socket buckets (bound path, else peer path) and the top few by count */
	struct fd_census_top sock_top[FD_CENSUS_TOP];
};

/* Walks `size` bytes of kinfo_file records.  0, or EPROTO (a record shorter than its own header, longer than the buffer, or a partial tail) / ENOMEM; *out is zeroed
 * first and is meaningless on an error. */
int fd_census_parse(const void *buf, size_t size, const struct fd_census_layout *layout, struct fd_census *out);

/* snprintf-style formatters (always NUL terminated; return the length written, truncated to cap - 1).  prefix is "host-memory:". */
size_t fd_census_format_summary(char *out, size_t cap, const char *prefix, const struct fd_census *census, long long nofile_soft);
size_t fd_census_format_top(char *out, size_t cap, const char *prefix, const struct fd_census *census, unsigned rank /* 0-based, < top_n */);
size_t fd_census_format_failure(char *out, size_t cap, const char *prefix, int status, size_t required);

/* D1: the fallback when kern.proc.filedesc is not readable (own-fds returned ENOENT in 164 of 164 samples).  Sweeps descriptors 0 .. limit - 1 with fstat and
 * classifies by st_mode: regular files and directories (bucketed by device and inode: there is no path), character and block devices (by rdev), sockets
 * (bucketed by listener path: getsockname, else getpeername), pipes and fifos, and mode 0 as a kqueue [INFERENCE: FreeBSD's kqueue_stat leaves st_mode 0].
 * Fills the same struct as fd_census_parse (special stays 0). *highest = one past the highest open descriptor found, to size the next sweep:
 * fd_census_sweep_limit(nofile_soft, last_highest). 0, or ENOMEM. */
int fd_census_sweep(struct fd_census *out, unsigned limit, unsigned *highest);
unsigned fd_census_sweep_limit(long long nofile_soft, unsigned last_highest);
size_t fd_census_format_sweep(char *out, size_t cap, const char *prefix, unsigned limit, unsigned highest, const struct fd_census *census);
size_t fd_census_format_sock_top(char *out, size_t cap, const char *prefix, const struct fd_census *census, unsigned rank);

#endif
