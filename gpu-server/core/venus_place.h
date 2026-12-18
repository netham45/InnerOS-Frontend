#ifndef PS5WL_VENUS_PLACE_H
#define PS5WL_VENUS_PLACE_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* Where the Venus ring thread and the stream workers may run.
 *
 * Every thread of gpud, the guest's vCPU threads (endpoint threads at 740, lease holders lent 710, the core's kthreads at 68) and Sony's own
 * threads share one run queue over the machine's logical CPUs, and nothing keeps the ring thread (the one thread a frame waits for) on one
 * CPU, or off the SMT sibling of a busy guest thread. A Linux VMM pins its I/O threads apart from its vCPUs; this is the part of that gpud can
 * do alone: it can narrow its own threads' CPU sets, it cannot narrow the guest's (the core's cpuset binding is deliberately unbound,
 * docs/ps5_p3/cpu_affinity.md), so what it gives the ring is a CPU set and a core of its own choosing, not exclusivity.
 *
 * Configuration (default: nothing, every thread is left to the scheduler): `PS5WL_VENUS_PLACE` or the one line of /data/inneros/venus-place,
 *    ring=<mask>|auto|off  workers=<mask>|auto|off
 * Masks are in the kernel's CPU numbering (what the sched lines print as cpuset_low64; user CPU n is internal 15 - n), hexadecimal with 0x or
 * decimal. `auto` is the highest SMT pair (internal 2k, 2k+1, an INFERENCE until the cpuid lines of a capture confirm it) of the thread's
 * allowed Game CPUs for the ring, and the two next pairs below it for the workers.
 *
 * Whatever is asked, the request is only ever a subset of what the thread already has (a wider set is refused by the kernel, and a set that
 * leaves the thread no runnable CPU would strand it), never one of Sony's system-only CPUs 0-2 (its services run there), and never fewer
 * than VENUS_PLACE_MIN_CPUS CPUs (a gate or a busy FIFO thread on a single CPU would starve it). A refusal leaves the thread as it was. */
enum venus_place_role { VENUS_PLACE_RING, VENUS_PLACE_WORKER, VENUS_PLACE_ROLES };

enum { VENUS_PLACE_MIN_CPUS = 2, VENUS_PLACE_SYSTEM_CPUS = 0x7, VENUS_PLACE_GATED_CPUS = 0x50 /* internal 4 and 6 */ };

struct venus_place_config {
    uint64_t mask[VENUS_PLACE_ROLES]; /* explicit request, 0 = none */
    bool automatic[VENUS_PLACE_ROLES];
};

enum venus_place_verdict {
    PLACE_OFF,      /* nothing configured for the role */
    PLACE_NO_SET,   /* the thread's current set could not be read */
    PLACE_EMPTY,    /* the request shares no CPU with what the thread may use */
    PLACE_TOO_FEW,  /* fewer than VENUS_PLACE_MIN_CPUS would be left */
    PLACE_SAME,     /* the thread is inside the request already: nothing to ask */
    PLACE_REQUEST,  /* ask the kernel for .request */
};
struct venus_place_decision {
    enum venus_place_verdict verdict;
    uint64_t request;
};

/* Parses a configuration; false (and *cfg all-off) when a token is not ring=/workers= with a mask, auto or off. */
bool venus_place_parse(const char *text, struct venus_place_config *cfg);

/* The pure part: what to ask for given the configuration, the thread's current CPU set (0 = unreadable) and the role. */
struct venus_place_decision venus_place_decide(const struct venus_place_config *cfg, enum venus_place_role role, uint64_t current);

/* The highest `pairs` SMT pairs (internal 2k, 2k+1, both in `usable`, none of them a system CPU), skipping the first `skip` pairs; the union. */
uint64_t venus_place_pairs(uint64_t usable, unsigned skip, unsigned pairs);

/* The calling thread's CPU set (internal numbering, low 64 CPUs) and the set size the kernel took; false when no size worked. */
bool venus_place_get(uint64_t *mask, size_t *size);
/* Narrows the calling thread to mask; the call's errno-style result (0 = done). */
int venus_place_set(uint64_t mask);

/* Reads the configuration once (environment, then the PS5 file), then decides and applies for the calling thread and logs one
 * `gpud venus place` line (and a `gpud venus cpuid` line naming the CPU it runs on). index distinguishes the workers. */
void venus_place_apply(enum venus_place_role role, unsigned index);
/* The test hook: replaces the configuration the first venus_place_apply would have read. */
void venus_place_configure(const struct venus_place_config *cfg);

/* What the CPU this thread is running on calls itself: the kernel's number (rdtscp's IA32_TSC_AUX), the APIC id, the core id and the thread
 * count per core CPUID leaf 0x8000001E reports (0 where a leaf is absent). Logged by venus_place_apply, so a capture of a few threads
 * migrating across CPUs builds the SMT map the `auto` rule guesses. */
struct venus_place_cpu { unsigned aux, apic, core, threads_per_core; };
struct venus_place_cpu venus_place_cpu_here(void);

#endif
