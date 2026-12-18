/* Linux host build of the PS5 variant of the renderer (tests/venus-context-teardown.c): FreeBSD's <pthread_np.h> has nothing the host needs; the affinity calls
 * venus_place.c makes are glibc's, on the cpu_set_t that sys/cpuset.h aliases. */
#pragma once
