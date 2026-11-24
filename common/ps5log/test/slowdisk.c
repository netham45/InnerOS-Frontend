/* LD_PRELOAD: every pwrite and fsync/fdatasync takes SLOWDISK_MS extra (an injected slow disk). */
#define _GNU_SOURCE
#include <dlfcn.h>
#include <stdlib.h>
#include <sys/types.h>
#include <time.h>
#include <unistd.h>
static void slow(void) { const char *e = getenv("SLOWDISK_MS"); long ms = e ? atol(e) : 300; struct timespec d = { ms / 1000, (ms % 1000) * 1000000L }; nanosleep(&d, NULL); }
ssize_t pwrite(int fd, const void *b, size_t n, off_t o) { static ssize_t (*r)(int, const void *, size_t, off_t); if (!r) r = dlsym(RTLD_NEXT, "pwrite"); slow(); return r(fd, b, n, o); }
int fsync(int fd) { static int (*r)(int); if (!r) r = dlsym(RTLD_NEXT, "fsync"); slow(); return r(fd); }
int fdatasync(int fd) { static int (*r)(int); if (!r) r = dlsym(RTLD_NEXT, "fdatasync"); slow(); return r(fd); }
