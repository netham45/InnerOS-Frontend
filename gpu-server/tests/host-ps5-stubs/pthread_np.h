/* Linux host build of the PS5 variant of the renderer (tests/venus-context-teardown.c): of FreeBSD's <pthread_np.h> the host needs only the thread id
 * (host_ps5_stubs.c); the affinity calls venus_place.c makes are glibc's, on the cpu_set_t that sys/cpuset.h aliases. */
#pragma once
int pthread_getthreadid_np(void);
