#define _GNU_SOURCE 1
#include "venus_place.h"

#include <errno.h>
#include <inttypes.h>
#include <pthread.h>
#include <sched.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#if defined(PS5WL_PS5) || defined(__FreeBSD__)
#include <pthread_np.h>
#include <sys/cpuset.h>
#endif
#if defined(__x86_64__)
#include <cpuid.h>
#endif
#ifdef PS5WL_PS5
#include "ps5log.h"
#else
#define ps5log(...) do { fprintf(stderr, __VA_ARGS__); fputc('\n', stderr); } while (0)
#endif

static unsigned popcount64(uint64_t v)
{
    unsigned n = 0;
    for (; v; v &= v - 1) n++;
    return n;
}

uint64_t venus_place_pairs(uint64_t usable, unsigned skip, unsigned pairs)
{
    uint64_t out = 0;
    unsigned taken = 0;
    for (int k = 31; k >= 0 && taken < pairs; k--) {
        const uint64_t pair = UINT64_C(3) << (2 * k);
        if ((usable & pair) != pair || (pair & VENUS_PLACE_SYSTEM_CPUS)) continue;
        if (skip) { skip--; continue; }
        out |= pair;
        taken++;
    }
    return out;
}

/* ---- the topology: which CPUs share an L3 (a CCX), which are SMT siblings ---- */

/* The CCX of each CPU the process has learned (any thread that ran on it, or the probe), for the lock-free lookups of the per-batch tallies. */
static _Atomic uint8_t ccx_of[VENUS_TOPO_CPUS];
static pthread_once_t ccx_once = PTHREAD_ONCE_INIT;

static void ccx_init(void)
{
    for (unsigned i = 0; i < VENUS_TOPO_CPUS; i++) atomic_init(&ccx_of[i], VENUS_TOPO_NONE);
}

unsigned venus_topo_ccx(unsigned cpu)
{
    pthread_once(&ccx_once, ccx_init);
    return cpu < VENUS_TOPO_CPUS ? atomic_load_explicit(&ccx_of[cpu], memory_order_relaxed) : VENUS_TOPO_NONE;
}

void venus_topo_set(unsigned cpu, unsigned ccx)
{
    pthread_once(&ccx_once, ccx_init);
    if (cpu < VENUS_TOPO_CPUS) atomic_store_explicit(&ccx_of[cpu], (uint8_t)ccx, memory_order_relaxed);
}

/* The CCX holding the most of `pool` (the CPUs a thread may use that are neither Sony's nor gated), a tie going to the higher id; the SMT cores of it, the one
 * with the highest CPU number first (on the console CCX 1 is CPUs 0-7: its APIC ids are 15 - n, and the ring lands on 6 and 7).
 * The ring gets the first core (two CPUs: both SMT threads, or
 * the first two cores when the CPUs are not SMT), the workers the next two cores, or whatever is left of the CCX.  False when a CPU of the pool is unknown:
 * a partial map would put a thread on the wrong CCX. */
bool venus_place_auto(const struct venus_topo *topo, uint64_t pool, struct venus_place_auto *out)
{
    memset(out, 0, sizeof(*out));
    if (!topo || !pool) return false;
    unsigned counts[256] = {0};
    for (unsigned cpu = 0; cpu < VENUS_TOPO_CPUS; cpu++) {
        if (!(pool & (UINT64_C(1) << cpu))) continue;
        const struct venus_topo_cpu *c = &topo->cpu[cpu];
        if (!c->valid || c->ccx == VENUS_TOPO_NONE) return false;
        counts[c->ccx]++;
    }
    int best = -1;
    for (int id = 0; id < 255; id++)
        if (counts[id] && (best < 0 || counts[id] >= counts[best])) best = id;
    if (best < 0) return false;
    uint64_t set = 0;
    for (unsigned cpu = 0; cpu < VENUS_TOPO_CPUS; cpu++)
        if ((pool & (UINT64_C(1) << cpu)) && topo->cpu[cpu].ccx == best) set |= UINT64_C(1) << cpu;

    /* cores of the CCX, highest CPU number first */
    uint64_t core_mask[VENUS_TOPO_CPUS] = {0};
    unsigned core_top[VENUS_TOPO_CPUS], ncores = 0;
    for (int cpu = VENUS_TOPO_CPUS - 1; cpu >= 0; cpu--) {
        if (!(set & (UINT64_C(1) << cpu))) continue;
        unsigned k = 0;
        while (k < ncores && topo->cpu[core_top[k]].core != topo->cpu[cpu].core) k++;
        if (k == ncores) core_top[ncores++] = (unsigned)cpu;
        core_mask[k] |= UINT64_C(1) << cpu;
    }
    uint64_t ring = 0, workers = 0;
    unsigned next = 0;
    while (next < ncores && popcount64(ring) < VENUS_PLACE_MIN_CPUS) ring |= core_mask[next++];
    for (unsigned taken = 0; next < ncores && taken < 2; taken++) workers |= core_mask[next++];
    if (!workers) workers = set & ~ring;
    if (!workers) workers = ring;
    out->ccx = (unsigned)best;
    out->ccx_set = set;
    out->ring = ring;
    out->workers = workers;
    return true;
}

struct venus_place_decision venus_place_decide(const struct venus_place_config *cfg, enum venus_place_role role, uint64_t current)
{
    if ((unsigned)role >= VENUS_PLACE_ROLES) return (struct venus_place_decision){ PLACE_OFF, 0 };
    uint64_t want = cfg->mask[role];
    if (!want && !cfg->automatic[role] && !cfg->whole_ccx[role]) return (struct venus_place_decision){ PLACE_OFF, 0 };
    if (!current) return (struct venus_place_decision){ PLACE_NO_SET, 0 };
    const uint64_t usable = current & ~(uint64_t)VENUS_PLACE_SYSTEM_CPUS;
    if (!want) {
        const uint64_t pool = usable & ~(uint64_t)VENUS_PLACE_GATED_CPUS;
        struct venus_place_auto a;
        if (venus_place_auto(cfg->topo, pool, &a)) {
            want = cfg->whole_ccx[role] ? a.ccx_set : role == VENUS_PLACE_RING ? a.ring : a.workers;
        } else if (cfg->whole_ccx[role]) {
            /* no topology: the CCX the console's CPUs 0-7 make (the BL4 run's place lines: aux 0-7 are CCX 1), which holds the pairs the workers' guess uses below */
            want = pool & VENUS_PLACE_GUESS_CCX;
        } else {
            /* no topology: the guess of the numbering, SMT pairs 2k, 2k+1 */
            want = role == VENUS_PLACE_RING ? venus_place_pairs(pool, 0, 1) : venus_place_pairs(pool, 1, 2);
        }
    }
    want &= usable;
    if (!want) return (struct venus_place_decision){ PLACE_EMPTY, 0 };
    if (popcount64(want) < VENUS_PLACE_MIN_CPUS) return (struct venus_place_decision){ PLACE_TOO_FEW, want };
    if (want == current) return (struct venus_place_decision){ PLACE_SAME, want };
    return (struct venus_place_decision){ PLACE_REQUEST, want };
}

bool venus_place_parse(const char *text, struct venus_place_config *cfg)
{
    memset(cfg, 0, sizeof(*cfg));
    if (!text) return true;
    char buf[160];
    if (strlen(text) >= sizeof(buf)) return false;
    strcpy(buf, text);
    struct venus_place_config out = {0};
    for (char *save = NULL, *tok = strtok_r(buf, " ,\t\r\n", &save); tok; tok = strtok_r(NULL, " ,\t\r\n", &save)) {
        enum venus_place_role role;
        const char *value;
        /* a bare word is for both roles: off, auto, ccx */
        if (!strcmp(tok, "off") || !strcmp(tok, "auto") || !strcmp(tok, "ccx")) {
            for (role = 0; role < VENUS_PLACE_ROLES; role++) {
                out.mask[role] = 0;
                out.automatic[role] = !strcmp(tok, "auto");
                out.whole_ccx[role] = !strcmp(tok, "ccx");
            }
            continue;
        }
        if (!strncmp(tok, "ring=", 5)) { role = VENUS_PLACE_RING; value = tok + 5; }
        else if (!strncmp(tok, "workers=", 8)) { role = VENUS_PLACE_WORKER; value = tok + 8; }
        else return false;
        out.mask[role] = 0;
        out.automatic[role] = out.whole_ccx[role] = false;
        if (!strcmp(value, "auto")) { out.automatic[role] = true; continue; }
        if (!strcmp(value, "ccx")) { out.whole_ccx[role] = true; continue; }
        if (!strcmp(value, "off")) continue;
        char *end;
        errno = 0;
        const unsigned long long m = strtoull(value, &end, 0);
        if (errno || end == value || *end) return false;
        out.mask[role] = m;
    }
    *cfg = out;
    return true;
}

#if defined(PS5WL_PS5) || defined(__FreeBSD__)
/* The set size the kernel took for a read; the same is used to write.  Every ring thread and stream worker reads its mask at start, so concurrent first calls
 * store the same value (found by ThreadSanitizer in tests/venus-context-teardown.c). */
static _Atomic size_t place_size;
#endif
/* How the last set that worked was made: 1 the SDK's pthread_setaffinity_np, 2 the raw cpuset call in venus_place_set (0: none has yet).  The first console run of this
 * placement (pf166, 2026-12-19 BL4) had every pthread_setaffinity_np refused with rc=1 (EPERM) while pthread_getaffinity_np answered: nothing was placed, the probe moved no
 * thread (cpus=0) and the ring went on over all 13 CPUs. */
static _Atomic int place_via;
static _Atomic int place_err[4]; /* the errno of the last refused attempt: the SDK's pthread_setaffinity_np (its return), the raw call with id -1, the raw call with the thread's id, the core's control op (negative errno) */
static _Atomic unsigned place_kerrno; /* the FreeBSD errno of a cpuset_setthread the core's control op made and the kernel refused */
#if defined(PS5WL_PS5) || defined(__FreeBSD__)
/* The core's LKL_CTL_CPUSET (core/include/lkl_core_abi.h): op 21, args {size, cmd (1 = SET), mask (user numbering in; the set afterwards out), allowed, kerrno, flags (1 = one CPU is enough)}. */
#define VENUS_CTL_CPUSET 21u
struct venus_cpuset_args {
    uint32_t size, cmd;
    uint64_t mask, allowed;
    uint32_t kerrno, flags;
};
extern int ps5wl_core_ctl(unsigned op, void *args) __attribute__((weak));
#endif

bool venus_place_get(uint64_t *mask, size_t *size)
{
    *mask = 0;
    *size = 0;
#if defined(PS5WL_PS5) || defined(__FreeBSD__)
    /* The console's kernel refused the SDK's 32-byte cpuset_t with ERANGE (every ring sched line of the SotTR captures said affinity_rc=34), so
     * ask with the sizes a smaller kernel set takes, smallest first. */
    uint64_t raw[16];
    for (size_t sz = 8; sz <= sizeof(raw); sz *= 2) {
        memset(raw, 0, sizeof(raw));
        if (!pthread_getaffinity_np(pthread_self(), sz, (cpuset_t *)raw)) {
            atomic_store_explicit(&place_size, sz, memory_order_relaxed);
            *size = sz;
            *mask = raw[0];
            return true;
        }
    }
    return false;
#elif defined(__linux__)
    cpu_set_t set;
    CPU_ZERO(&set);
    if (pthread_getaffinity_np(pthread_self(), sizeof(set), &set)) return false;
    for (unsigned i = 0; i < 64 && i < CPU_SETSIZE; i++)
        if (CPU_ISSET(i, &set)) *mask |= UINT64_C(1) << i;
    *size = sizeof(set);
    return true;
#else
    return false;
#endif
}

int venus_place_set(uint64_t mask)
{
#if defined(PS5WL_PS5) || defined(__FreeBSD__)
    if (!atomic_load_explicit(&place_size, memory_order_relaxed)) {
        uint64_t cur;
        size_t sz;
        if (!venus_place_get(&cur, &sz)) return EINVAL;
    }
    /* The core's own control op first (LKL_CTL_CPUSET, lkl-freebsd b962448): the console refuses a payload's pthread_setaffinity_np and cpuset_setaffinity, and the core applies the set to the
     * calling thread with Sony's cpuset_setthread, as it does for its kthreads, clipped to the Game CPUs and the CPU-mode gate.  A core without the op answers EINVAL / ENOSYS and the attempts below
     * are made as before; ps5wl_core_ctl is the frontend's (weak: the library links without it).  A single-CPU mask (the topology probe's helper) says so, the core's floor is two. */
    {
        struct venus_cpuset_args ca = { .size = sizeof(ca), .cmd = 1, .mask = mask, .flags = (mask & (mask - 1)) ? 0u : 1u };
        const int crc = ps5wl_core_ctl ? ps5wl_core_ctl(VENUS_CTL_CPUSET, &ca) : -ENOSYS;
        atomic_store_explicit(&place_err[3], crc, memory_order_relaxed);
        atomic_store_explicit(&place_kerrno, ca.kerrno, memory_order_relaxed);
        if (!crc) {
            atomic_store_explicit(&place_via, 4, memory_order_relaxed);
            return 0;
        }
    }
    uint64_t raw[16] = {0};
    raw[0] = mask;
    const int rc = pthread_setaffinity_np(pthread_self(), atomic_load_explicit(&place_size, memory_order_relaxed), (const cpuset_t *)raw);
    atomic_store_explicit(&place_err[0], rc, memory_order_relaxed);
    if (!rc) {
        atomic_store_explicit(&place_via, 1, memory_order_relaxed);
        return 0;
    }
    /* What ps5_module_loader's pin_to_core does, which works on the console: the kernel's own call for the calling thread (CPU_LEVEL_WHICH, CPU_WHICH_TID, id -1) with a 16
     * byte set in the KERNEL's numbering (internal = 15 - user, docs/PS5_AFFINITY_TEST.md).  A mask that holds no system-only (user 13-15) and no gated CPU (user 9, 11) has
     * none of the kernel's 0, 1, 2, 4 and 6 either, so a wrong guess of the numbering can put the thread on other Game CPUs but never where it cannot run.
     * pf244: both calls failed on every ring and worker (`rc=1 now=1fff`, the thread never moved; the ring changed CPU 1800 times a second, half of them across the CCXs).  The errno of each
     * attempt is in the place line now (err=), and a third attempt names the thread by its id instead of -1. */
#ifndef __linux__ /* the Linux host build of this variant has no such call */
    uint64_t kernel[2] = {0};
    for (unsigned user = 0; user < 16; user++)
        if (mask & (UINT64_C(1) << user)) kernel[0] |= UINT64_C(1) << (15 - user);
    if (!(mask >> 16) && kernel[0]) {
        if (!cpuset_setaffinity(CPU_LEVEL_WHICH, CPU_WHICH_TID, -1, 16, (const cpuset_t *)kernel)) {
            atomic_store_explicit(&place_via, 2, memory_order_relaxed);
            return 0;
        }
        atomic_store_explicit(&place_err[1], errno, memory_order_relaxed);
        if (!cpuset_setaffinity(CPU_LEVEL_WHICH, CPU_WHICH_TID, (id_t)pthread_getthreadid_np(), 16, (const cpuset_t *)kernel)) {
            atomic_store_explicit(&place_via, 3, memory_order_relaxed);
            return 0;
        }
        atomic_store_explicit(&place_err[2], errno, memory_order_relaxed);
    }
#endif
    return rc;
#elif defined(__linux__)
    cpu_set_t set;
    CPU_ZERO(&set);
    for (unsigned i = 0; i < 64 && i < CPU_SETSIZE; i++)
        if (mask & (UINT64_C(1) << i)) CPU_SET(i, &set);
    return pthread_setaffinity_np(pthread_self(), sizeof(set), &set);
#else
    (void)mask;
    return ENOSYS;
#endif
}

struct venus_place_cpu venus_place_cpu_here(void)
{
    struct venus_place_cpu c = { .ccx = VENUS_TOPO_NONE };
#if defined(__x86_64__)
    unsigned lo, hi, aux;
    __asm__ volatile("rdtscp" : "=a"(lo), "=d"(hi), "=c"(aux) : : "memory");
    c.aux = aux & 0xfff;
    unsigned a, b, cc, d;
    if (__get_cpuid(1, &a, &b, &cc, &d)) c.apic = b >> 24;
    if (__get_cpuid_max(0, NULL) >= 0xb) {
        __cpuid_count(0xb, 0, a, b, cc, d);
        if (b & 0xffff) c.apic = d; /* the x2APIC id, where the leaf is valid */
    }
    if (__get_cpuid_max(0x80000000, NULL) >= 0x8000001e) {
        __cpuid(0x8000001e, a, b, cc, d);
        c.core = b & 0xff;
        c.threads_per_core = ((b >> 8) & 0xff) + 1;
        c.node = cc & 0xff;
    }
    /* the logical processors that share the L3 (CPUID 0x8000001D, the cache level 3): a CCX of a Zen part; Linux's l3 id is the APIC id shifted by its
     * order */
    if (__get_cpuid_max(0x80000000, NULL) >= 0x8000001d) {
        for (unsigned sub = 0; sub < 8; sub++) {
            __cpuid_count(0x8000001d, sub, a, b, cc, d);
            if (!(a & 0x1f)) break;
            if (((a >> 5) & 7) == 3) c.share = ((a >> 14) & 0xfff) + 1;
        }
        if (c.share) {
            unsigned shift = 0;
            while ((1u << shift) < c.share) shift++;
            c.ccx = (c.apic >> shift) & 0xff;
        }
    }
#endif
    return c;
}

/* One-shot probe: a helper thread of its own is moved to each CPU in turn and asks the CPU what it is.  It never touches a system or gated CPU (the caller's
 * `usable` leaves those out), and is waited for 100 ms at most: a CPU that refuses to run it only costs the map. */
struct probe_state {
    uint64_t cpus;
    struct venus_topo topo;
    unsigned mismatches;
    atomic_bool started, done;
};
static struct probe_state probe;

static void *probe_main(void *arg)
{
    (void)arg;
    for (unsigned cpu = 0; cpu < VENUS_TOPO_CPUS; cpu++) {
        if (!(probe.cpus & (UINT64_C(1) << cpu)) || venus_place_set(UINT64_C(1) << cpu)) continue;
        const struct venus_place_cpu c = venus_place_cpu_here();
        if (c.aux != cpu) { probe.mismatches++; continue; }
        probe.topo.cpu[cpu] = (struct venus_topo_cpu){ true, (uint8_t)c.aux, (uint8_t)c.apic, (uint8_t)c.core, (uint8_t)c.ccx, (uint8_t)c.node, (uint8_t)c.share };
    }
    atomic_store_explicit(&probe.done, true, memory_order_release);
    return NULL;
}

bool venus_place_probe(uint64_t cpus, struct venus_topo *out, unsigned *mismatches)
{
    memset(out, 0, sizeof(*out));
    *mismatches = 0;
#if defined(__x86_64__)
    if (atomic_exchange(&probe.started, true)) return false;
    probe.cpus = cpus;
    pthread_t t;
    pthread_attr_t attr;
    pthread_attr_init(&attr);
    pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
    const int rc = pthread_create(&t, &attr, probe_main, NULL);
    pthread_attr_destroy(&attr);
    if (rc) return false;
    for (unsigned i = 0; i < 500 && !atomic_load_explicit(&probe.done, memory_order_acquire); i++) {
        const struct timespec nap = { .tv_nsec = 200000 };
        nanosleep(&nap, NULL);
    }
    if (!atomic_load_explicit(&probe.done, memory_order_acquire)) return false;
    *out = probe.topo;
    *mismatches = probe.mismatches;
    for (unsigned cpu = 0; cpu < VENUS_TOPO_CPUS; cpu++)
        if (out->cpu[cpu].valid) venus_topo_set(cpu, out->cpu[cpu].ccx);
    return true;
#else
    (void)cpus;
    return false;
#endif
}

/* ---- where a thread's work ran: migrations, CCX residency ---- */

#define TALLY_LOAD(f) __atomic_load_n(&(f), __ATOMIC_RELAXED)
#define TALLY_BUMP(f) __atomic_store_n(&(f), (f) + 1, __ATOMIC_RELAXED)

void venus_place_tally_note(struct venus_place_tally *t, unsigned cpu)
{
    unsigned ccx = venus_topo_ccx(cpu);
    if (ccx == VENUS_TOPO_NONE && cpu < VENUS_TOPO_CPUS) {
        /* A CPU nobody has been on yet: this thread is on it now (the number came from rdtscp a moment ago), so it can say which CCX it is.  Once per CPU,
         * whatever the answer. */
        static _Atomic bool tried[VENUS_TOPO_CPUS];
        if (!atomic_exchange_explicit(&tried[cpu], true, memory_order_relaxed)) {
            const struct venus_place_cpu here = venus_place_cpu_here();
            if (here.aux == cpu && here.ccx != VENUS_TOPO_NONE) {
                venus_topo_set(cpu, here.ccx);
                ccx = here.ccx;
            }
        }
    }
    TALLY_BUMP(t->samples);
    if (ccx == VENUS_TOPO_NONE) TALLY_BUMP(t->unknown);
    else TALLY_BUMP(t->ccx[ccx < VENUS_TALLY_CCX ? ccx : VENUS_TALLY_CCX - 1]);
    const unsigned last = t->last_plus1;
    if (last && last - 1 != cpu) {
        TALLY_BUMP(t->migrations);
        const unsigned before = venus_topo_ccx(last - 1);
        if (before != VENUS_TOPO_NONE && ccx != VENUS_TOPO_NONE && before != ccx) TALLY_BUMP(t->cross_ccx);
    }
    t->last_plus1 = cpu + 1;
}

void venus_place_tally_snapshot(const struct venus_place_tally *t, struct venus_place_tally *out)
{
    out->samples = TALLY_LOAD(t->samples);
    out->migrations = TALLY_LOAD(t->migrations);
    out->cross_ccx = TALLY_LOAD(t->cross_ccx);
    out->unknown = TALLY_LOAD(t->unknown);
    for (unsigned i = 0; i < VENUS_TALLY_CCX; i++) out->ccx[i] = TALLY_LOAD(t->ccx[i]);
    out->last_plus1 = 0;
}

void venus_place_tally_add(struct venus_place_tally *sum, const struct venus_place_tally *t)
{
    sum->samples += t->samples;
    sum->migrations += t->migrations;
    sum->cross_ccx += t->cross_ccx;
    sum->unknown += t->unknown;
    for (unsigned i = 0; i < VENUS_TALLY_CCX; i++) sum->ccx[i] += t->ccx[i];
}

size_t venus_place_tally_format(const struct venus_place_tally *t, double seconds, char *out, size_t cap)
{
    size_t at = 0;
    const double per_s = seconds > 0 ? t->migrations / seconds : 0;
    const double cross = t->migrations ? 100. * t->cross_ccx / t->migrations : 0;
    at += snprintf(out + at, cap - at, " samples=%" PRIu64 " migrations=%" PRIu64 " (%.2f/s) cross_ccx=%" PRIu64 " (%.1f%% of migrations) unknown_ccx=%" PRIu64 " ccx=",
                   t->samples, t->migrations, per_s, t->cross_ccx, cross, t->unknown);
    bool any = false;
    for (unsigned i = 0; i < VENUS_TALLY_CCX && at < cap; i++) {
        if (!t->ccx[i]) continue;
        at += snprintf(out + at, cap - at, "%s%u:%" PRIu64, any ? "," : "", i, t->ccx[i]);
        any = true;
    }
    if (!any && at < cap) at += snprintf(out + at, cap - at, "-");
    return at < cap ? at : cap - 1;
}

/* ---- applying ---- */

static pthread_mutex_t place_lock = PTHREAD_MUTEX_INITIALIZER;
static bool place_loaded, topo_tried, topo_ok, place_default;
static struct venus_place_config place_cfg;
static struct venus_topo place_topo;

static void load_locked(void)
{
    if (place_loaded) return;
    place_loaded = true;
    const char *text = getenv("PS5WL_VENUS_PLACE");
    char line[160];
#ifdef PS5WL_PS5
    if (!text) {
        FILE *f = fopen("/data/inneros/venus-place", "r");
        if (f) {
            if (fgets(line, sizeof(line), f)) text = line;
            fclose(f);
        }
    }
#endif
    if (!venus_place_parse(text, &place_cfg)) {
        ps5log("gpud venus place config refused (want off, auto, ccx, or ring=<mask>|auto|ccx|off workers=<mask>|auto|ccx|off): %s", text);
        memset(&place_cfg, 0, sizeof(place_cfg));
    }
#ifdef PS5WL_PS5
    /* On the console the ring and its workers are kept inside one CCX unless the environment or the file says otherwise (`off` is the kill switch).  The ring gets the whole
     * CCX and the workers their two cores of it: tests/ring-bench/place-bench.c (kvmhost, a ring at a priority above 14 vCPU-like threads) finds a ring pinned to one SMT pair
     * 3-7% slower than a free one (it never migrates anyway, and a free ring takes an idle core instead of the pair whose sibling is busy), and a CCX-sized set the same as free. */
    if (!text) {
        place_cfg.whole_ccx[VENUS_PLACE_RING] = true;
        place_cfg.automatic[VENUS_PLACE_WORKER] = true;
        place_default = true;
    }
#endif
}

void venus_place_configure(const struct venus_place_config *cfg)
{
    pthread_mutex_lock(&place_lock);
    place_loaded = true;
    place_cfg = *cfg;
    if (cfg->topo) {
        place_topo = *cfg->topo;
        topo_tried = topo_ok = true;
    }
    pthread_mutex_unlock(&place_lock);
}

static const char *const verdict_name[] = { "off", "no-set", "empty", "too-few", "same", "request" };

/* The topology, once: probed by the first thread that asks for a placement (the probe is the one thing that needs a CPU set wider than the request). */
static void topo_locked(uint64_t current)
{
    if (topo_tried) return;
    topo_tried = true;
    unsigned mismatches = 0;
    const uint64_t cpus = current & ~(uint64_t)VENUS_PLACE_SYSTEM_CPUS & ~(uint64_t)VENUS_PLACE_GATED_CPUS;
    topo_ok = venus_place_probe(cpus, &place_topo, &mismatches);
    unsigned known = 0;
    for (unsigned cpu = 0; cpu < VENUS_TOPO_CPUS; cpu++) {
        const struct venus_topo_cpu *c = &place_topo.cpu[cpu];
        if (!c->valid) continue;
        known++;
        ps5log("gpud venus topo cpu=%u aux=%u apic=%u core=%u ccx=%u node=%u l3_share=%u", cpu, c->aux, c->apic, c->core, c->ccx, c->node, c->share);
    }
    ps5log("gpud venus topo probed=%d cpus=%u of %" PRIx64 " numbering_mismatches=%u", topo_ok, known, cpus, mismatches);
    if (!known) topo_ok = false;
}

void venus_place_apply(enum venus_place_role role, unsigned index)
{
    uint64_t current = 0, now = 0;
    size_t size = 0;
    const bool have = venus_place_get(&current, &size);

    pthread_mutex_lock(&place_lock);
    load_locked();
    struct venus_place_config cfg = place_cfg;
    const bool wants = cfg.automatic[role] || cfg.whole_ccx[role];
    if (wants && have) topo_locked(current);
    cfg.topo = topo_ok ? &place_topo : NULL;
    struct venus_place_auto autoset = {0};
    const bool grouped = topo_ok && venus_place_auto(&place_topo, current & ~(uint64_t)VENUS_PLACE_SYSTEM_CPUS & ~(uint64_t)VENUS_PLACE_GATED_CPUS, &autoset);
    pthread_mutex_unlock(&place_lock);

    struct venus_place_decision d = venus_place_decide(&cfg, role, have ? current : 0);
    int rc = 0;
    now = current;
    if (d.verdict == PLACE_REQUEST) {
        rc = venus_place_set(d.request);
        size_t unused;
        if (!venus_place_get(&now, &unused)) now = 0;
    }
    const struct venus_place_cpu cpu = venus_place_cpu_here();
    venus_topo_set(cpu.aux, cpu.ccx);
    ps5log("gpud venus place role=%s index=%u verdict=%s current=%" PRIx64 " request=%" PRIx64 " rc=%d via=%d err=%d/%d/%d/%d kerrno=%u now=%" PRIx64
           " size=%zu cpu=%u apic=%u core=%u threads_per_core=%u ccx=%u node=%u l3_share=%u topology=%s ccx_set=%" PRIx64 " best_ccx=%d default=%d",
           role == VENUS_PLACE_RING ? "ring" : "worker", index, verdict_name[d.verdict], current, d.request, rc, atomic_load_explicit(&place_via, memory_order_relaxed),
           atomic_load_explicit(&place_err[0], memory_order_relaxed), atomic_load_explicit(&place_err[1], memory_order_relaxed), atomic_load_explicit(&place_err[2], memory_order_relaxed),
           atomic_load_explicit(&place_err[3], memory_order_relaxed), atomic_load_explicit(&place_kerrno, memory_order_relaxed), now, size,
           cpu.aux, cpu.apic, cpu.core, cpu.threads_per_core, cpu.ccx, cpu.node, cpu.share, grouped ? "ccx" : "guess",
           grouped ? autoset.ccx_set : 0, grouped ? (int)autoset.ccx : -1, place_default);
}
