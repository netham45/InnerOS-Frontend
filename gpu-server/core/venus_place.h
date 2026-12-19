#ifndef PS5WL_VENUS_PLACE_H
#define PS5WL_VENUS_PLACE_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* Where the Venus ring thread and the stream workers may run.
 *
 * The console's CPU is a Zen 2: 8 cores in two 4-core CCXs, each CCX with its own 4 MB of L3, the two joined by the Infinity Fabric, in front of GDDR6.
 * A thread that moves from one CCX to the other leaves its warm L3 behind, and a cache line shared by threads on both CCXs (the ring's head and tail,
 * the descriptor wrappers the ring writes and a worker reads, a command buffer a worker writes and a submit reads) crosses the fabric every time.  Every
 * thread of gpud, the guest's vCPU threads (endpoint threads at 740, lease holders lent 710, the core's kthreads at 68) and Sony's own threads share one
 * run queue over the machine's logical CPUs, and nothing kept the ring thread (the one thread a frame waits for) or its workers in one CCX.  This is the
 * part of the fix gpud can do alone: it can narrow its own threads' CPU sets, it cannot narrow the guest's (see "The guest" below).
 *
 * Default on the console: `ring=auto workers=auto`, now by topology: the CCX that holds the most CPUs the thread may use, the ring on one SMT core of
 * it (the highest), the workers on the next two cores of the same CCX.  Configuration (the environment, then the one line of /data/inneros/venus-place;
 * either one, even an empty one, replaces the default):
 *    off | auto | ccx                      both roles
 *    ring=<mask>|auto|ccx|off  workers=<mask>|auto|ccx|off
 * `off` is the kill switch (nothing is probed, no thread is moved); `ccx` gives a role the whole CCX; masks use the numbering of pthread_{get,set}affinity_np, the one
 * the sched lines print (`current=1fff`: the 13 Game CPUs 0-12; rdtscp's TSC_AUX is the same number; the raw cpuset syscall counts the other way, internal = 15 - n),
 * hexadecimal with 0x or decimal.  Elsewhere than the console nothing is on unless asked.
 *
 * The topology is not assumed: the first thread that asks for a placement starts a helper that moves itself to each CPU the thread may use (never a
 * system-only CPU 13-15, never the gated 9 and 11) and asks the CPU what it is: rdtscp's IA32_TSC_AUX (which must equal the CPU number asked for, or the
 * numbering is not what the masks use and the probe is refused), the core and node of CPUID 0x8000001E, and the CCX: the logical processors that share the
 * L3 (CPUID 0x8000001D) give the shift of the APIC id.  One `gpud venus topo` line per CPU and a summary say what it found.  Without a map (no CPUID, a
 * probe that did not finish in 100 ms, a CPU of the pool unknown) `auto` falls back to the old guess of SMT pairs (CPUs 2k, 2k+1; the console's APIC id is 15 - n, so they are one core).
 *
 * Whatever is asked, the request is only ever a subset of what the thread already has (a wider set is refused by the kernel, and a set that leaves the
 * thread no runnable CPU would strand it), never one of Sony's system-only CPUs 13-15 (its services run there), and never fewer than VENUS_PLACE_MIN_CPUS
 * CPUs (a gate or a busy FIFO thread on a single CPU would starve it). A refusal leaves the thread as it was.
 *
 * The guest.  The guest's threads that write the ring (the game's render thread on a vCPU thread of the core) are the core's, not gpud's: its endpoint and
 * kernel threads are confined at BOOT to the 13 Game CPUs (PS5WL_CPUS=game, docs/PS5_AFFINITY_TEST.md) and nothing finer; a per-thread
 * cpuset call on a guest thread is the thing docs/ps5_p3/cpu_affinity.md says not to bind yet.  Whether the writers share a CCX with the ring is what the
 * residency tallies below cannot say about them; see DESIGN.md. */
enum venus_place_role { VENUS_PLACE_RING, VENUS_PLACE_WORKER, VENUS_PLACE_ROLES };

enum { VENUS_PLACE_MIN_CPUS = 2, VENUS_PLACE_SYSTEM_CPUS = 0xe000 /* 13-15 (internal 0-2) */, VENUS_PLACE_GATED_CPUS = 0x0a00 /* 9 and 11 (internal 6 and 4) */,
       VENUS_PLACE_GUESS_CCX = 0x00ff /* CPUs 0-7: the CCX the console's numbering gives, used when the topology is unknown */ };

enum { VENUS_TOPO_CPUS = 64, VENUS_TOPO_NONE = 0xff, VENUS_TALLY_CCX = 4 };

/* What one CPU said of itself. */
struct venus_topo_cpu { bool valid; uint8_t aux, apic, core, ccx, node, share; };
struct venus_topo { struct venus_topo_cpu cpu[VENUS_TOPO_CPUS]; };

struct venus_place_config {
    uint64_t mask[VENUS_PLACE_ROLES]; /* explicit request, 0 = none */
    bool automatic[VENUS_PLACE_ROLES];
    bool whole_ccx[VENUS_PLACE_ROLES]; /* the whole CCX the auto rule picks */
    const struct venus_topo *topo;      /* what venus_place_decide may use; NULL = the guess of the numbering */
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

/* Parses a configuration; false (and *cfg all-off) when a token is not off/auto/ccx or ring=/workers= with a mask, auto, ccx or off. */
bool venus_place_parse(const char *text, struct venus_place_config *cfg);

/* The pure part: what to ask for given the configuration, the thread's current CPU set (0 = unreadable) and the role. */
struct venus_place_decision venus_place_decide(const struct venus_place_config *cfg, enum venus_place_role role, uint64_t current);

/* The old guess: the highest `pairs` SMT pairs (CPUs 2k, 2k+1, both in `usable`, none of them a system CPU), skipping the first `skip` pairs; the union. */
uint64_t venus_place_pairs(uint64_t usable, unsigned skip, unsigned pairs);

/* What the topology says to do with `pool` (the CPUs a thread may use that are neither system nor gated): the CCX with the most of them (a tie: the higher id),
 * its CPUs, the ring's core(s) and the workers' (the next two cores, else the rest of the CCX).  False when `topo` is NULL or does not know a CPU of the pool. */
struct venus_place_auto { unsigned ccx; uint64_t ccx_set, ring, workers; };
bool venus_place_auto(const struct venus_topo *topo, uint64_t pool, struct venus_place_auto *out);

/* The calling thread's CPU set (the SDK's numbering, low 64 CPUs) and the set size the kernel took; false when no size worked. */
bool venus_place_get(uint64_t *mask, size_t *size);
/* Narrows the calling thread to mask; the call's errno-style result (0 = done). */
int venus_place_set(uint64_t mask);

/* Reads the configuration once (environment, then the PS5 file), probes the topology once when a placement is asked for, then decides and applies for the
 * calling thread and logs one `gpud venus place` line.  index distinguishes the workers. */
void venus_place_apply(enum venus_place_role role, unsigned index);
/* The test hook: replaces the configuration the first venus_place_apply would have read (and, when cfg->topo is set, the topology). */
void venus_place_configure(const struct venus_place_config *cfg);

/* What the CPU this thread is running on calls itself: the kernel's number (rdtscp's IA32_TSC_AUX), the APIC id (x2APIC where valid), the core id, the thread
 * count per core, the node (CPUID 0x8000001E), the logical processors that share its L3 and the CCX that makes of the APIC id (VENUS_TOPO_NONE where a leaf is
 * absent). */
struct venus_place_cpu { unsigned aux, apic, core, threads_per_core, node, share, ccx; };
struct venus_place_cpu venus_place_cpu_here(void);

/* Probes `cpus` (a mask of the CPUs to visit) with a helper thread, waiting 100 ms at most; true with *out filled for the CPUs that answered, and the number
 * of CPUs whose rdtscp number was not the one asked for in *mismatches.  Once per process: a second call returns false. */
bool venus_place_probe(uint64_t cpus, struct venus_topo *out, unsigned *mismatches);

/* The CCX of a CPU (rdtscp's number) as far as any thread of the process has learned it, VENUS_TOPO_NONE when not; lock-free. venus_topo_set is the test hook. */
unsigned venus_topo_ccx(unsigned cpu);
void venus_topo_set(unsigned cpu, unsigned ccx);

/* Where a thread's work ran, one note per batch or job: how often it changed CPU, how often that changed CCX, the work seen per CCX. One writer; a reader
 * takes a snapshot (relaxed loads). */
struct venus_place_tally {
    uint64_t samples, migrations, cross_ccx, unknown, ccx[VENUS_TALLY_CCX];
    unsigned last_plus1; /* the CPU of the last note, plus one; the writer's */
};
void venus_place_tally_note(struct venus_place_tally *t, unsigned cpu);
void venus_place_tally_snapshot(const struct venus_place_tally *t, struct venus_place_tally *out);
void venus_place_tally_add(struct venus_place_tally *sum, const struct venus_place_tally *t);
/* " samples=N migrations=N (x/s) cross_ccx=N (y% of migrations) unknown_ccx=N ccx=0:n,1:n"; returns the length written. */
size_t venus_place_tally_format(const struct venus_place_tally *t, double seconds, char *out, size_t cap);

/* The CPU the calling thread is on, as rdtscp's IA32_TSC_AUX says (0 off x86). */
static inline unsigned venus_place_aux(void)
{
#if defined(__x86_64__)
    unsigned lo, hi, aux;
    __asm__ volatile("rdtscp" : "=a"(lo), "=d"(hi), "=c"(aux) : : "memory");
    return aux & 0xfff;
#else
    return 0;
#endif
}

#endif
