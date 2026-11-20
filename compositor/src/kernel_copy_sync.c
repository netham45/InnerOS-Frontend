/* The PS5 SDK CRT uses one pipe/socket pair for all kernel_copyin/out calls.
 * Early CRT kernel copies precede imported pthread functions: pass them through
 * until ps5wl enables synchronization from main(), before it starts threads.
 * Thereafter serialize all copies, including those originating inside crt1.o.
 * crt1.o treats any nonnegative read/write as a full copy; intercept only its
 * active copy's raw pipe I/O to complete short transfers and reject EOF.
 */
#include <errno.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stddef.h>
#include <stdint.h>
#include <sys/syscall.h>
#include "kernel_copy_sync.h"

enum copy_direction { COPY_IN = 1, COPY_OUT = 2 };

static atomic_bool copy_ready = ATOMIC_VAR_INIT(0);
static pthread_mutex_t copy_lock = PTHREAD_MUTEX_INITIALIZER;
static atomic_uintptr_t copy_owner = ATOMIC_VAR_INIT(0);
/* Accessed only by the thread that owns copy_lock. */
static enum copy_direction copy_direction;

extern int __real_kernel_copyin(const void *src, uint64_t dst, size_t size);
extern int __real_kernel_copyout(uint64_t src, void *dst, size_t size);
extern long __real___crt_syscall(long number, long a1, long a2, long a3,
                               long a4, long a5, long a6);
void ps5wl_kernel_copy_sync_enable(void) {
    atomic_store_explicit(&copy_ready, 1, memory_order_release);
}


int __wrap_kernel_copyin(const void *src, uint64_t dst, size_t size) {
    if (!atomic_load_explicit(&copy_ready, memory_order_acquire))
        return __real_kernel_copyin(src, dst, size);
    int rc = pthread_mutex_lock(&copy_lock);
    if (rc) { errno = rc; return -1; }
    copy_direction = COPY_IN;
    atomic_store_explicit(&copy_owner, (uintptr_t)pthread_self(), memory_order_release);
    rc = __real_kernel_copyin(src, dst, size);
    atomic_store_explicit(&copy_owner, 0, memory_order_release);
    pthread_mutex_unlock(&copy_lock);
    return rc;
}

int __wrap_kernel_copyout(uint64_t src, void *dst, size_t size) {
    if (!atomic_load_explicit(&copy_ready, memory_order_acquire))
        return __real_kernel_copyout(src, dst, size);
    int rc = pthread_mutex_lock(&copy_lock);
    if (rc) { errno = rc; return -1; }
    copy_direction = COPY_OUT;
    atomic_store_explicit(&copy_owner, (uintptr_t)pthread_self(), memory_order_release);
    rc = __real_kernel_copyout(src, dst, size);
    atomic_store_explicit(&copy_owner, 0, memory_order_release);
    pthread_mutex_unlock(&copy_lock);
    return rc;
}

/* crt1.o forwards up to six syscall arguments through this seven-word ABI. */
long __wrap___crt_syscall(long number, long a1, long a2, long a3,
                         long a4, long a5, long a6) {
    uintptr_t owner = atomic_load_explicit(&copy_owner, memory_order_acquire);
    if (!owner || owner != (uintptr_t)pthread_self() ||
        !((copy_direction == COPY_OUT && number == SYS_read) ||
          (copy_direction == COPY_IN && number == SYS_write)) || a3 <= 0) {
        return __real___crt_syscall(number, a1, a2, a3, a4, a5, a6);
    }

    size_t size = (size_t)a3;
    size_t copied = 0;
    while (copied < size) {
        long got = __real___crt_syscall(number, a1,
                                      (long)((uintptr_t)a2 + copied),
                                      (long)(size - copied), a4, a5, a6);
        if (got < 0) return got;
        if (!got || (size_t)got > size - copied) {
            errno = EIO;
            return -1;
        }
        copied += (size_t)got;
    }
    return (long)size;
}
