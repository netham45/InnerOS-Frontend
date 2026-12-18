#define _GNU_SOURCE 1
#include "venus_place.h"

#include <errno.h>
#include <inttypes.h>
#include <pthread.h>
#include <sched.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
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

struct venus_place_decision venus_place_decide(const struct venus_place_config *cfg, enum venus_place_role role, uint64_t current)
{
    if ((unsigned)role >= VENUS_PLACE_ROLES) return (struct venus_place_decision){ PLACE_OFF, 0 };
    uint64_t want = cfg->mask[role];
    if (!want && !cfg->automatic[role]) return (struct venus_place_decision){ PLACE_OFF, 0 };
    if (!current) return (struct venus_place_decision){ PLACE_NO_SET, 0 };
    const uint64_t usable = current & ~(uint64_t)VENUS_PLACE_SYSTEM_CPUS;
    if (cfg->automatic[role] && !want) {
        const uint64_t pool = usable & ~(uint64_t)VENUS_PLACE_GATED_CPUS;
        want = role == VENUS_PLACE_RING ? venus_place_pairs(pool, 0, 1) : venus_place_pairs(pool, 1, 2);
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
        if (!strncmp(tok, "ring=", 5)) { role = VENUS_PLACE_RING; value = tok + 5; }
        else if (!strncmp(tok, "workers=", 8)) { role = VENUS_PLACE_WORKER; value = tok + 8; }
        else return false;
        if (!strcmp(value, "auto")) { out.automatic[role] = true; out.mask[role] = 0; continue; }
        if (!strcmp(value, "off")) { out.automatic[role] = false; out.mask[role] = 0; continue; }
        char *end;
        errno = 0;
        const unsigned long long m = strtoull(value, &end, 0);
        if (errno || end == value || *end) return false;
        out.mask[role] = m;
        out.automatic[role] = false;
    }
    *cfg = out;
    return true;
}

#include <stdatomic.h>
#if defined(PS5WL_PS5) || defined(__FreeBSD__)
/* The set size the kernel took for a read; the same is used to write.  Every ring thread and stream worker reads its mask at start, so concurrent first calls
 * store the same value (found by ThreadSanitizer in tests/venus-context-teardown.c). */
static _Atomic size_t place_size;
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
    uint64_t raw[16] = {0};
    raw[0] = mask;
    return pthread_setaffinity_np(pthread_self(), atomic_load_explicit(&place_size, memory_order_relaxed), (const cpuset_t *)raw);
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
    struct venus_place_cpu c = {0};
#if defined(__x86_64__)
    unsigned lo, hi, aux;
    __asm__ volatile("rdtscp" : "=a"(lo), "=d"(hi), "=c"(aux) : : "memory");
    c.aux = aux & 0xfff;
    unsigned a, b, cc, d;
    if (__get_cpuid(1, &a, &b, &cc, &d)) c.apic = b >> 24;
    if (__get_cpuid_max(0x80000000, NULL) >= 0x8000001e) {
        __cpuid(0x8000001e, a, b, cc, d);
        c.core = b & 0xff;
        c.threads_per_core = ((b >> 8) & 0xff) + 1;
    }
#endif
    return c;
}

static pthread_mutex_t place_lock = PTHREAD_MUTEX_INITIALIZER;
static bool place_loaded;
static struct venus_place_config place_cfg;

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
        ps5log("gpud venus place config refused (want ring=<mask>|auto|off workers=<mask>|auto|off): %s", text);
        memset(&place_cfg, 0, sizeof(place_cfg));
    }
}

void venus_place_configure(const struct venus_place_config *cfg)
{
    pthread_mutex_lock(&place_lock);
    place_loaded = true;
    place_cfg = *cfg;
    pthread_mutex_unlock(&place_lock);
}

static const char *const verdict_name[] = { "off", "no-set", "empty", "too-few", "same", "request" };

void venus_place_apply(enum venus_place_role role, unsigned index)
{
    pthread_mutex_lock(&place_lock);
    load_locked();
    const struct venus_place_config cfg = place_cfg;
    pthread_mutex_unlock(&place_lock);

    uint64_t current = 0, now = 0;
    size_t size = 0;
    const bool have = venus_place_get(&current, &size);
    struct venus_place_decision d = venus_place_decide(&cfg, role, have ? current : 0);
    int rc = 0;
    now = current;
    if (d.verdict == PLACE_REQUEST) {
        rc = venus_place_set(d.request);
        size_t unused;
        if (!venus_place_get(&now, &unused)) now = 0;
    }
    const struct venus_place_cpu cpu = venus_place_cpu_here();
    ps5log("gpud venus place role=%s index=%u verdict=%s current=%" PRIx64 " request=%" PRIx64 " rc=%d now=%" PRIx64
           " size=%zu cpu=%u apic=%u core=%u threads_per_core=%u",
           role == VENUS_PLACE_RING ? "ring" : "worker", index, verdict_name[d.verdict], current, d.request, rc, now, size,
           cpu.aux, cpu.apic, cpu.core, cpu.threads_per_core);
}
