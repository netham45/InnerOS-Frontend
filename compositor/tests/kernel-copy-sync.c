#include <assert.h>
#include <errno.h>
#include <pthread.h>
#include <sched.h>
#include <stdatomic.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/syscall.h>
#include "../src/kernel_copy_sync.h"

#define THREADS 8
#define ROUNDS 64
#define BYTES 48
#define MAX_TRANSFER 11

extern int __wrap_kernel_copyin(const void *, uint64_t, size_t);
extern int __wrap_kernel_copyout(uint64_t, void *, size_t);
extern long __wrap___crt_syscall(long, long, long, long, long, long, long);

/* Models the SDK's one process-global pipe backing address. The real CRT has
 * the same shared state but doesn't check read/write return counts. */
static atomic_uintptr_t pipe_address;
static atomic_size_t pipe_offset;
static atomic_uint raw_calls;
static atomic_int force_eof;
static atomic_int force_error;

long __real___crt_syscall(long number, long fd, long buffer, long size,
                         long a4, long a5, long a6) {
    (void)fd; (void)a4; (void)a5; (void)a6;
    atomic_fetch_add(&raw_calls, 1);
    if (atomic_load(&force_error)) { errno = EFAULT; return -1; }
    if (atomic_load(&force_eof)) return 0;
    size_t transferred = (size_t)size < MAX_TRANSFER ? (size_t)size : MAX_TRANSFER;
    unsigned char *backing = (unsigned char *)atomic_load(&pipe_address);
    size_t at = atomic_fetch_add(&pipe_offset, transferred);
    if (number == SYS_read) memcpy((void *)(uintptr_t)buffer, backing + at, transferred);
    else if (number == SYS_write) memcpy(backing + at, (void *)(uintptr_t)buffer, transferred);
    else assert(!"unexpected raw syscall");
    return (long)transferred;
}

int __real_kernel_copyout(uint64_t src, void *dst, size_t size) {
    atomic_store(&pipe_address, (uintptr_t)src);
    atomic_store(&pipe_offset, 0);
    sched_yield();
    long got = __wrap___crt_syscall(SYS_read, 3, (long)(uintptr_t)dst,
                                   (long)size, 0, 0, 0);
    return got < 0 ? -1 : 0; /* Mirrors SDK: positive short copy reports 0. */
}

int __real_kernel_copyin(const void *src, uint64_t dst, size_t size) {
    atomic_store(&pipe_address, (uintptr_t)dst);
    atomic_store(&pipe_offset, 0);
    sched_yield();
    long got = __wrap___crt_syscall(SYS_write, 4, (long)(uintptr_t)src,
                                   (long)size, 0, 0, 0);
    return got < 0 ? -1 : 0;
}

static void *run_copy(void *argument) {
    uintptr_t id = (uintptr_t)argument;
    unsigned char source[BYTES], destination[BYTES];
    memset(source, (unsigned char)(id + 1), sizeof(source));
    for (unsigned round = 0; round < ROUNDS; round++) {
        memset(destination, 0, sizeof(destination));
        if ((round & 1) == 0)
            assert(__wrap_kernel_copyout((uintptr_t)source, destination, BYTES) == 0);
        else
            assert(__wrap_kernel_copyin(source, (uintptr_t)destination, BYTES) == 0);
        assert(memcmp(source, destination, BYTES) == 0);
    }
    return NULL;
}

int main(void) {
    /* CRT startup occurs before pthread imports; only the single-threaded
     * pass-through is permitted until main explicitly enables the lock. */
    unsigned char early_source[BYTES] = {42}, early_destination[BYTES] = {0};
    assert(__wrap_kernel_copyout((uintptr_t)early_source, early_destination,
                                 BYTES) == 0);
    assert(early_destination[0] == 42);
    assert(early_destination[MAX_TRANSFER] == 0);
    ps5wl_kernel_copy_sync_enable();

    pthread_t threads[THREADS];
    for (uintptr_t i = 0; i < THREADS; i++)
        assert(pthread_create(&threads[i], NULL, run_copy, (void *)i) == 0);
    for (unsigned i = 0; i < THREADS; i++)
        assert(pthread_join(threads[i], NULL) == 0);
    assert(atomic_load(&raw_calls) >= THREADS * ROUNDS * (BYTES / MAX_TRANSFER + 1));

    unsigned char source[BYTES] = {42}, destination[BYTES] = {0};
    atomic_store(&force_eof, 1);
    assert(__wrap_kernel_copyout((uintptr_t)source, destination, BYTES) == -1);
    assert(errno == EIO);
    atomic_store(&force_eof, 0);
    atomic_store(&force_error, 1);
    assert(__wrap_kernel_copyin(source, (uintptr_t)destination, BYTES) == -1);
    assert(errno == EFAULT);
    atomic_store(&force_error, 0);

    atomic_store(&pipe_address, (uintptr_t)source);
    atomic_store(&pipe_offset, 0);
    assert(__wrap___crt_syscall(SYS_read, 3, (long)(uintptr_t)destination,
                               BYTES, 0, 0, 0) == MAX_TRANSFER);
    puts("kernel-copy-sync: early CRT, concurrent copies, partial I/O, EOF/error and unrelated syscalls PASS");
    return 0;
}
