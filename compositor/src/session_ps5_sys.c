/* The raw private syscall 210 into the attached core (PS5 only).  Kept out of session_ps5.c so a host test can link a fake core instead. */
#if defined(PS5WL_PS5) && defined(PS5WL_SESSION) && PS5WL_SESSION

#include "lkl_core_abi.h"
#include "runtime.h"

int ps5wl_boot_errno;

#ifdef PS5WL_BOOT_RECIPE_TEST
/* Host fake of only the raw dispatch; BOOT accounting still uses this adapter. */
int ps5wl_core_ctl_raw(unsigned op, void *args);
#else
#include <stdint.h>
#include <pthread.h>
#include "backend/ps5/ps5.h"
#include <wlr/util/log.h>

#define CTL_SYSCALL 210

/* The carry flag carries a positive FreeBSD errno in rax. */
static inline int ps5wl_core_ctl_raw(unsigned op, void *args) {
	register uint64_t rax __asm__("rax") = CTL_SYSCALL;
	register uint64_t rdi __asm__("rdi") = op;
	register uint64_t rsi __asm__("rsi") = (uint64_t)(uintptr_t)args;
	register uint64_t rdx __asm__("rdx") = 0;
	unsigned char carry;

	__asm__ volatile("syscall\n\tsetc %[cf]" : "+a"(rax), "+D"(rdi), "+S"(rsi), "+d"(rdx), [cf] "=qm"(carry)
			: : "rcx", "r8", "r9", "r10", "memory", "cc");
	return carry ? -(int)rax : 0;
}
#endif

/* Returns 0 or negative errno. Do not mistake recipe or BRIDGE errors for BOOT. */
int ps5wl_core_ctl(unsigned op, void *args) {
	if (op != LKL_CTL_BOOT)
		return ps5wl_core_ctl_raw(op, args);
#ifndef PS5WL_BOOT_RECIPE_TEST
	const struct lkl_ctl_boot_args *boot = args;
	wlr_log(WLR_INFO, "session: entering core BOOT syscall root_size=%llu ram=%llu gpu_flags=%#x thread=%p stack=%p",
			(unsigned long long)boot->disks[0].size,
			(unsigned long long)boot->ram_bytes, boot->gpu_flags,
			(void *)(uintptr_t)pthread_self(), (void *)&boot);
	ps5_safety_boot_begin();
#endif
	int rc = ps5wl_core_ctl_raw(op, args);
	ps5wl_boot_errno = rc < 0 ? -rc : 0;
#ifndef PS5WL_BOOT_RECIPE_TEST
	ps5_safety_boot_end();
	wlr_log(WLR_INFO, "session: core BOOT syscall returned rc=%d", rc);
#endif
	return rc;
}

#endif
