/* The raw private syscall 210 into the attached core (PS5 only).  Kept out of session_ps5.c so a host test can link a fake core instead. */
#if defined(PS5WL_PS5) && defined(PS5WL_SESSION) && PS5WL_SESSION

#include <stdint.h>

#define CTL_SYSCALL 210

/* Returns 0 or a negative errno (the carry flag carries a FreeBSD errno in rax). */
int ps5wl_core_ctl(unsigned op, void *args) {
	register uint64_t rax __asm__("rax") = CTL_SYSCALL;
	register uint64_t rdi __asm__("rdi") = op;
	register uint64_t rsi __asm__("rsi") = (uint64_t)(uintptr_t)args;
	register uint64_t rdx __asm__("rdx") = 0;
	unsigned char carry;

	__asm__ volatile("syscall\n\tsetc %[cf]" : "+a"(rax), "+D"(rdi), "+S"(rsi), "+d"(rdx), [cf] "=qm"(carry)
			: : "rcx", "r8", "r9", "r10", "r11", "memory", "cc");
	return carry ? -(int)rax : 0;
}

#endif
