/* Allocation census core; see ps5wl_census.h for the contract. No allocation, no printing, no thread-local storage on the hook paths
 * (the PS5 SDK's emulated TLS allocates on first touch: a TLS access inside a malloc hook would recurse). */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include "ps5wl_census.h"

#include <link.h>

#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <string.h>

/* 0 (the release build profile): only the module table, which the fatal handler resolves code addresses with. */
#ifndef PS5WL_ALLOC_CENSUS
#define PS5WL_ALLOC_CENSUS 1
#endif

#define SHARDS 64u
#define SLOTS_PER_SHARD (1u << 15)
#define SHARD_FULL_AT (SLOTS_PER_SHARD / 4u * 3u)
#define SITES (1u << 14)
#define SITE_PROBES 256u
#define MAP_SEGS 8192u
#define MAX_MODULES 64u
#define LOCK_SPINS 1024u        /* ~20-40 us: a busy shard drops the event (counted) instead of holding a hot path */

#define RELAXED memory_order_relaxed

struct entry {
    uintptr_t ptr;      /* 0 = empty */
    uint32_t site;      /* site index (low 16 bits) | the allocating thread's ledger slot + 1 (high 16 bits; 0: no slot) */
    uint32_t usable;
};
#define SITE_OF(v) ((v) & 0xffffu)
#define TAG_OF(v) ((v) >> 16)

struct shard {
    atomic_uint lock;
    uint32_t count;
    struct entry slots[SLOTS_PER_SHARD];
};

struct site {
    atomic_uint state;  /* 0 empty, 1 being filled, 2 ready */
    uint32_t kind;      /* 0 heap, 1 anonymous mmap */
    uintptr_t pcs[PS5WL_CENSUS_DEPTH];
    atomic_ullong live_n, live_bytes, alloc_n, alloc_bytes, free_n, free_bytes;
    atomic_ullong xfree_n, xfree_bytes;   /* heap frees made by another thread than the one that allocated the block */
    atomic_uint cls_live[PS5WL_CENSUS_CLASSES];
    /* report thread only */
    uint64_t prev_live_bytes, prev_alloc_n, prev_xfree_bytes;
};

struct seg {
    uintptr_t start, end;   /* start == 0: free */
    uint32_t site;
};

struct mod {
    char name[48];
    uintptr_t base, end;
    unsigned char build_id[20];
    uint8_t build_id_len;       /* 0: unknown (a loader that maps no PT_NOTE, or an ELF-header registration) */
};

struct class_counter {
    atomic_ullong n, bytes;
    char pad[48];
};

static struct mod modules[MAX_MODULES];
static atomic_uint module_count, module_lock;

static inline void cpu_pause(void)
{
#if defined(__x86_64__) || defined(__i386__)
    __builtin_ia32_pause();
#endif
}

static inline int trylock(atomic_uint *l)
{
    for (unsigned i = 0; i < LOCK_SPINS; ++i) {
        unsigned expected = 0;
        if (atomic_compare_exchange_weak_explicit(l, &expected, 1, memory_order_acquire, RELAXED))
            return 1;
        cpu_pause();
    }
    return 0;
}

static inline void unlock(atomic_uint *l) { atomic_store_explicit(l, 0, memory_order_release); }

#if PS5WL_ALLOC_CENSUS
static struct shard shards[SHARDS];
static struct site sites[SITES];
static struct seg segs[MAP_SEGS];
static atomic_uint seg_lock;
static struct class_counter classes[PS5WL_CENSUS_CLASSES];
static struct class_counter xclasses[PS5WL_CENSUS_CLASSES];   /* cross-thread frees by size class (cumulative) */
static atomic_flag reporting = ATOMIC_FLAG_INIT;
static atomic_ullong missed_lock, table_full, site_full, unmatched_free, replaced, xfree_n, xfree_bytes;

/* Per-thread ledger: one slot per pthread_self() value, claimed lock-free on a thread's first hooked call (no allocation, no thread-local).
 * A block's slot travels in its table entry, so a free by another thread still releases the allocating thread's bytes.  An owner id (the
 * gpud/Venus context a thread works for; 0 = the process) is set by ps5wl_census_thread_set and inherited by threads a thread starts. */
#define THREADS 512u
#define THREAD_PROBES 32u
struct tslot {
    atomic_uintptr_t key;           /* pthread_self(); 0 = free */
    atomic_uint owner, role;
    atomic_ullong live, peak, alloc_n, alloc_bytes, free_n, free_bytes, xfree_bytes;
};
static struct tslot tslots[THREADS];
static atomic_ullong heap_live, heap_peak, tslot_full;

static inline void peak_max(atomic_ullong *p, uint64_t v)
{
    unsigned long long old = atomic_load_explicit(p, RELAXED);
    while (v > old && !atomic_compare_exchange_weak_explicit(p, &old, v, RELAXED, RELAXED)) {}
}

static inline uint64_t mix(uint64_t x)
{
    x ^= x >> 33;
    x *= 0xff51afd7ed558ccdull;
    x ^= x >> 33;
    x *= 0xc4ceb9fe1a85ec53ull;
    x ^= x >> 33;
    return x;
}

/* Ledger slot + 1 of the calling thread (0 when the table is full).  pthread_self() reads the thread pointer: no allocation, no thread-local variable.
 * The allocator reuses a thread structure for a new thread, so a thread that ends calls ps5wl_census_thread_exit: its slot is freed when nothing it
 * allocated is outstanding, and otherwise kept as an orphan under the key (pthread_self() | 1, never a thread pointer) so that the next thread on the
 * same structure claims a fresh slot and starts from zero; the orphan keeps its owner and role and what its blocks still hold (the heap a finished thread
 * left behind), and is recycled once those blocks are freed.  A slot being recycled holds RESERVED_KEY while its counters are zeroed. */
#define ORPHAN_BIT ((uintptr_t)1)
#define RESERVED_KEY UINTPTR_MAX
static void slot_zero(struct tslot *t)
{
    atomic_store_explicit(&t->owner, 0, RELAXED);
    atomic_store_explicit(&t->role, 0, RELAXED);
    atomic_store_explicit(&t->live, 0, RELAXED);
    atomic_store_explicit(&t->peak, 0, RELAXED);
    atomic_store_explicit(&t->alloc_n, 0, RELAXED);
    atomic_store_explicit(&t->alloc_bytes, 0, RELAXED);
    atomic_store_explicit(&t->free_n, 0, RELAXED);
    atomic_store_explicit(&t->free_bytes, 0, RELAXED);
    atomic_store_explicit(&t->xfree_bytes, 0, RELAXED);
}
static inline uint32_t thread_tag(void)
{
    const uintptr_t me = (uintptr_t)pthread_self();
    const uint64_t h = mix((uint64_t)me);
    /* the thread's own slot first: a recyclable orphan earlier in the chain must not shadow it */
    for (unsigned n = 0; n < THREAD_PROBES; ++n) {
        const unsigned i = (unsigned)((h + n) & (THREADS - 1u));
        const uintptr_t k = atomic_load_explicit(&tslots[i].key, RELAXED);
        if (k == me) return i + 1u;
        if (k == 0) break;                        /* a slot is never emptied again (an ended thread's slot becomes an orphan), so the chain ends here */
    }
    for (unsigned n = 0; n < THREAD_PROBES; ++n) {
        const unsigned i = (unsigned)((h + n) & (THREADS - 1u));
        struct tslot *t = &tslots[i];
        uintptr_t k = atomic_load_explicit(&t->key, RELAXED);
        if (k == me) return i + 1u;
        if (k == 0) {
            uintptr_t expected = 0;
            if (atomic_compare_exchange_strong_explicit(&t->key, &expected, me, memory_order_acq_rel, RELAXED) || expected == me)
                return i + 1u;
        } else if ((k & ORPHAN_BIT) && k != RESERVED_KEY && atomic_load_explicit(&t->live, RELAXED) == 0) {
            /* an orphan whose blocks are all freed: recycle it for this thread */
            uintptr_t expected = k;
            if (atomic_compare_exchange_strong_explicit(&t->key, &expected, RESERVED_KEY, memory_order_acq_rel, RELAXED)) {
                slot_zero(t);
                atomic_store_explicit(&t->key, me, memory_order_release);
                return i + 1u;
            }
        }
    }
    atomic_fetch_add_explicit(&tslot_full, 1, RELAXED);
    return 0;
}

static inline unsigned class_of(size_t usable)
{
    unsigned c = usable ? 64u - (unsigned)__builtin_clzll((unsigned long long)usable) : 0u;
    return c < PS5WL_CENSUS_CLASSES ? c : PS5WL_CENSUS_CLASSES - 1u;
}

void ps5wl_census_walk(uintptr_t frame, uintptr_t pcs[PS5WL_CENSUS_DEPTH])
{
    for (unsigned i = 0; i < PS5WL_CENSUS_DEPTH; ++i) pcs[i] = 0;
    if (!frame || (frame & 7u)) return;
    const uintptr_t *f = (const uintptr_t *)frame;
    pcs[0] = f[1];
    uintptr_t next = f[0];
    for (unsigned i = 1; i < PS5WL_CENSUS_DEPTH; ++i) {
        if (!next || (next & 7u) || next <= frame || next - frame > 65536u) break;
        f = (const uintptr_t *)next;
        pcs[i] = f[1];
        frame = next;
        next = f[0];
    }
}

/* ---- sites ---- */

static int site_get(const uintptr_t pcs[PS5WL_CENSUS_DEPTH], uint32_t kind)
{
    const uint64_t h = mix(pcs[0] * 3u ^ pcs[1] * 5u ^ pcs[2] * 7u ^ (uint64_t)kind * 0x9e3779b97f4a7c15ull);
    for (unsigned n = 0; n < SITE_PROBES; ++n) {
        const unsigned i = (unsigned)((h + n) & (SITES - 1u));
        struct site *s = &sites[i];
        unsigned st = atomic_load_explicit(&s->state, memory_order_acquire);
        if (st == 0) {
            unsigned expected = 0;
            if (atomic_compare_exchange_strong_explicit(&s->state, &expected, 1, memory_order_acquire, RELAXED)) {
                s->kind = kind;
                for (unsigned k = 0; k < PS5WL_CENSUS_DEPTH; ++k) s->pcs[k] = pcs[k];
                atomic_store_explicit(&s->state, 2, memory_order_release);
                return (int)i;
            }
            st = atomic_load_explicit(&s->state, memory_order_acquire);
        }
        while (st == 1) {                       /* another thread is writing the key: a few instructions */
            cpu_pause();
            st = atomic_load_explicit(&s->state, memory_order_acquire);
        }
        if (s->kind == kind && s->pcs[0] == pcs[0] && s->pcs[1] == pcs[1] && s->pcs[2] == pcs[2]) return (int)i;
    }
    return -1;
}

static inline void site_add(struct site *s, size_t bytes, unsigned cls)
{
    atomic_fetch_add_explicit(&s->live_n, 1, RELAXED);
    atomic_fetch_add_explicit(&s->live_bytes, bytes, RELAXED);
    atomic_fetch_add_explicit(&s->alloc_n, 1, RELAXED);
    atomic_fetch_add_explicit(&s->alloc_bytes, bytes, RELAXED);
    atomic_fetch_add_explicit(&s->cls_live[cls], 1, RELAXED);
}

static inline void site_sub(struct site *s, size_t bytes, unsigned cls)
{
    atomic_fetch_sub_explicit(&s->live_n, 1, RELAXED);
    atomic_fetch_sub_explicit(&s->live_bytes, bytes, RELAXED);
    atomic_fetch_add_explicit(&s->free_n, 1, RELAXED);
    atomic_fetch_add_explicit(&s->free_bytes, bytes, RELAXED);
    atomic_fetch_sub_explicit(&s->cls_live[cls], 1, RELAXED);
}

/* ---- heap pointer table ---- */

static inline struct shard *shard_of(uintptr_t p, uint64_t *h)
{
    *h = mix((uint64_t)p >> 3);
    return &shards[*h & (SHARDS - 1u)];
}

static void release_entry(uint32_t site, uint32_t usable)
{
    const unsigned cls = class_of(usable);
    site_sub(&sites[SITE_OF(site)], usable, cls);
    atomic_fetch_sub_explicit(&classes[cls].n, 1, RELAXED);
    atomic_fetch_sub_explicit(&classes[cls].bytes, usable, RELAXED);
    atomic_fetch_sub_explicit(&heap_live, usable, RELAXED);
    if (TAG_OF(site)) {
        struct tslot *t = &tslots[TAG_OF(site) - 1u];
        atomic_fetch_sub_explicit(&t->live, usable, RELAXED);
        atomic_fetch_add_explicit(&t->free_n, 1, RELAXED);
        atomic_fetch_add_explicit(&t->free_bytes, usable, RELAXED);
    }
}

void ps5wl_census_alloc(const void *ptr, size_t usable, const uintptr_t pcs[PS5WL_CENSUS_DEPTH])
{
    if (!ptr) return;
    const uintptr_t p = (uintptr_t)ptr;
    const int si = site_get(pcs, 0);
    if (si < 0) {
        atomic_fetch_add_explicit(&site_full, 1, RELAXED);
        return;
    }
    if (usable > 0xffffffffu) usable = 0xffffffffu;
    const uint32_t key = (uint32_t)si | thread_tag() << 16;
    uint64_t h;
    struct shard *sh = shard_of(p, &h);
    if (!trylock(&sh->lock)) {
        atomic_fetch_add_explicit(&missed_lock, 1, RELAXED);
        return;
    }
    const unsigned mask = SLOTS_PER_SHARD - 1u;
    unsigned i = (unsigned)((h >> 6) & mask);
    int placed = 0;
    uint32_t old_site = 0, old_usable = 0;
    int had_old = 0;
    if (sh->count >= SHARD_FULL_AT) {
        /* still replace an existing key; refuse a new one */
        for (unsigned n = 0; n < SLOTS_PER_SHARD; ++n, i = (i + 1) & mask) {
            if (sh->slots[i].ptr == p) {
                old_site = sh->slots[i].site; old_usable = sh->slots[i].usable; had_old = 1;
                sh->slots[i].site = key; sh->slots[i].usable = (uint32_t)usable; placed = 1;
                break;
            }
            if (!sh->slots[i].ptr) break;
        }
    } else {
        for (unsigned n = 0; n < SLOTS_PER_SHARD; ++n, i = (i + 1) & mask) {
            if (sh->slots[i].ptr == p) {
                old_site = sh->slots[i].site; old_usable = sh->slots[i].usable; had_old = 1;
                sh->slots[i].site = key; sh->slots[i].usable = (uint32_t)usable; placed = 1;
                break;
            }
            if (!sh->slots[i].ptr) {
                sh->slots[i] = (struct entry){p, key, (uint32_t)usable};
                sh->count++;
                placed = 1;
                break;
            }
        }
    }
    unlock(&sh->lock);
    if (!placed) {
        atomic_fetch_add_explicit(&table_full, 1, RELAXED);
        return;
    }
    if (had_old) {                      /* the earlier free of this address was missed */
        atomic_fetch_add_explicit(&replaced, 1, RELAXED);
        release_entry(old_site, old_usable);
    }
    const unsigned cls = class_of(usable);
    site_add(&sites[si], usable, cls);
    atomic_fetch_add_explicit(&classes[cls].n, 1, RELAXED);
    atomic_fetch_add_explicit(&classes[cls].bytes, usable, RELAXED);
    peak_max(&heap_peak, atomic_fetch_add_explicit(&heap_live, usable, RELAXED) + usable);
    if (TAG_OF(key)) {
        struct tslot *t = &tslots[TAG_OF(key) - 1u];
        peak_max(&t->peak, atomic_fetch_add_explicit(&t->live, usable, RELAXED) + usable);
        atomic_fetch_add_explicit(&t->alloc_n, 1, RELAXED);
        atomic_fetch_add_explicit(&t->alloc_bytes, usable, RELAXED);
    }
}

void ps5wl_census_free(const void *ptr)
{
    if (!ptr) return;
    const uintptr_t p = (uintptr_t)ptr;
    uint64_t h;
    struct shard *sh = shard_of(p, &h);
    if (!trylock(&sh->lock)) {
        atomic_fetch_add_explicit(&missed_lock, 1, RELAXED);
        return;
    }
    const unsigned mask = SLOTS_PER_SHARD - 1u;
    unsigned i = (unsigned)((h >> 6) & mask);
    int found = 0;
    uint32_t site = 0, usable = 0;
    for (unsigned n = 0; n < SLOTS_PER_SHARD; ++n, i = (i + 1) & mask) {
        if (!sh->slots[i].ptr) break;
        if (sh->slots[i].ptr != p) continue;
        found = 1;
        site = sh->slots[i].site;
        usable = sh->slots[i].usable;
        /* backward-shift deletion keeps probe chains intact without tombstones */
        unsigned hole = i;
        for (unsigned k = (hole + 1) & mask;; k = (k + 1) & mask) {
            if (!sh->slots[k].ptr) break;
            uint64_t hh;
            (void)shard_of(sh->slots[k].ptr, &hh);
            const unsigned home = (unsigned)((hh >> 6) & mask);
            /* the entry at k may move into the hole unless its home lies cyclically in (hole, k] */
            const int in_range = hole <= k ? (home > hole && home <= k) : (home > hole || home <= k);
            if (in_range) continue;
            sh->slots[hole] = sh->slots[k];
            hole = k;
        }
        sh->slots[hole].ptr = 0;
        sh->count--;
        break;
    }
    unlock(&sh->lock);
    if (!found) {
        atomic_fetch_add_explicit(&unmatched_free, 1, RELAXED);
        return;
    }
    if (TAG_OF(site) != thread_tag()) {
        if (TAG_OF(site)) atomic_fetch_add_explicit(&tslots[TAG_OF(site) - 1u].xfree_bytes, usable, RELAXED);
        struct site *s = &sites[SITE_OF(site)];
        atomic_fetch_add_explicit(&s->xfree_n, 1, RELAXED);
        atomic_fetch_add_explicit(&s->xfree_bytes, usable, RELAXED);
        atomic_fetch_add_explicit(&xfree_n, 1, RELAXED);
        atomic_fetch_add_explicit(&xfree_bytes, usable, RELAXED);
        atomic_fetch_add_explicit(&xclasses[class_of(usable)].n, 1, RELAXED);
        atomic_fetch_add_explicit(&xclasses[class_of(usable)].bytes, usable, RELAXED);
    }
    release_entry(site, usable);
}

/* ---- anonymous mappings ---- */

static void seg_drop(struct seg *g, uintptr_t cut_lo, uintptr_t cut_hi)
{
    /* caller holds seg_lock; removes [cut_lo, cut_hi) from g */
    struct site *s = &sites[g->site];
    const uintptr_t lo = cut_lo > g->start ? cut_lo : g->start;
    const uintptr_t hi = cut_hi < g->end ? cut_hi : g->end;
    const uint64_t bytes = hi - lo;
    atomic_fetch_sub_explicit(&s->live_bytes, bytes, RELAXED);
    if (lo == g->start && hi == g->end) {
        atomic_fetch_sub_explicit(&s->live_n, 1, RELAXED);
        atomic_fetch_add_explicit(&s->free_n, 1, RELAXED);
        g->start = g->end = 0;
    } else if (lo == g->start) {
        g->start = hi;
    } else if (hi == g->end) {
        g->end = lo;
    } else {
        for (unsigned i = 0; i < MAP_SEGS; ++i) {
            if (segs[i].start) continue;
            segs[i] = (struct seg){hi, g->end, g->site};
            atomic_fetch_add_explicit(&s->live_n, 1, RELAXED);
            g->end = lo;
            return;
        }
        atomic_fetch_add_explicit(&table_full, 1, RELAXED);   /* the right-hand rest is no longer tracked */
        g->end = lo;
    }
    atomic_fetch_add_explicit(&s->free_bytes, bytes, RELAXED);
}

void ps5wl_census_unmap(const void *addr, size_t len)
{
    if (!addr || !len) return;
    const uintptr_t lo = (uintptr_t)addr;
    if (lo > UINTPTR_MAX - len) return;
    const uintptr_t hi = lo + len;
    if (!trylock(&seg_lock)) {
        atomic_fetch_add_explicit(&missed_lock, 1, RELAXED);
        return;
    }
    for (unsigned i = 0; i < MAP_SEGS; ++i) {
        struct seg *g = &segs[i];
        if (g->start && g->end > lo && g->start < hi) seg_drop(g, lo, hi);
    }
    unlock(&seg_lock);
}

void ps5wl_census_map(const void *addr, size_t len, const uintptr_t pcs[PS5WL_CENSUS_DEPTH])
{
    if (!addr || !len) return;
    const uintptr_t lo = (uintptr_t)addr;
    if (lo > UINTPTR_MAX - len) return;
    const int si = site_get(pcs, 1);
    if (si < 0) {
        atomic_fetch_add_explicit(&site_full, 1, RELAXED);
        return;
    }
    if (!trylock(&seg_lock)) {
        atomic_fetch_add_explicit(&missed_lock, 1, RELAXED);
        return;
    }
    int placed = 0;
    for (unsigned i = 0; i < MAP_SEGS; ++i) {
        if (segs[i].start) continue;
        segs[i] = (struct seg){lo, lo + len, (uint32_t)si};
        placed = 1;
        break;
    }
    unlock(&seg_lock);
    if (!placed) {
        atomic_fetch_add_explicit(&table_full, 1, RELAXED);
        return;
    }
    struct site *s = &sites[si];
    atomic_fetch_add_explicit(&s->live_n, 1, RELAXED);
    atomic_fetch_add_explicit(&s->live_bytes, len, RELAXED);
    atomic_fetch_add_explicit(&s->alloc_n, 1, RELAXED);
    atomic_fetch_add_explicit(&s->alloc_bytes, len, RELAXED);
}

#endif /* PS5WL_ALLOC_CENSUS */

/* ---- modules ---- */

static void module_add(const char *name, uintptr_t base, uintptr_t end, const unsigned char *build_id, unsigned build_id_len)
{
    while (!trylock(&module_lock)) {}
    unsigned n = atomic_load_explicit(&module_count, RELAXED);
    for (unsigned i = 0; i < n; ++i)
        if (modules[i].base == base) {
            if (!modules[i].build_id_len && build_id_len) {          /* registered without an id (the ELF-header path): the loader walk supplies it */
                memcpy(modules[i].build_id, build_id, build_id_len);
                modules[i].build_id_len = (uint8_t)build_id_len;
            }
            unlock(&module_lock);
            return;
        }
    if (n < MAX_MODULES) {
        snprintf(modules[n].name, sizeof(modules[n].name), "%s", name ? name : "?");
        modules[n].base = base;
        modules[n].end = end;
        modules[n].build_id_len = (uint8_t)(build_id_len <= sizeof(modules[n].build_id) ? build_id_len : 0);
        if (modules[n].build_id_len) memcpy(modules[n].build_id, build_id, modules[n].build_id_len);
        atomic_store_explicit(&module_count, n + 1, memory_order_release);
    }
    unlock(&module_lock);
}

void ps5wl_census_module(const char *name, uintptr_t base, uintptr_t end)
{
    module_add(name, base, end, NULL, 0);
}

int ps5wl_census_module_line(unsigned index, char *out, size_t n)
{
    if (index >= atomic_load_explicit(&module_count, memory_order_acquire)) return 0;
    char hex[2 * sizeof(modules[0].build_id) + 1] = "-";
    for (unsigned i = 0; i < modules[index].build_id_len; ++i)
        snprintf(hex + 2 * i, sizeof(hex) - 2 * i, "%02x", modules[index].build_id[i]);
    snprintf(out, n, "census: module name=%s base=0x%llx end=0x%llx build_id=%s", modules[index].name, (unsigned long long)modules[index].base,
             (unsigned long long)modules[index].end, hex);
    return 1;
}

struct elf_ehdr {
    unsigned char ident[16];
    uint16_t type, machine;
    uint32_t version;
    uint64_t entry, phoff, shoff;
    uint32_t flags;
    uint16_t ehsize, phentsize, phnum, shentsize, shnum, shstrndx;
};
struct elf_phdr {
    uint32_t type, flags;
    uint64_t offset, vaddr, paddr, filesz, memsz, align;
};
struct elf_dyn {
    int64_t tag;
    uint64_t val;
};

int ps5wl_census_module_from_elf(const void *ehdr_ptr, const char *fallback)
{
    const struct elf_ehdr *eh = ehdr_ptr;
    if (!eh || eh->ident[0] != 0x7f || eh->ident[1] != 'E' || eh->ident[2] != 'L' || eh->ident[3] != 'F' || eh->ident[4] != 2) return -1;
    const struct elf_phdr *ph = (const struct elf_phdr *)((const char *)eh + eh->phoff);
    uint64_t lo = UINT64_MAX, hi = 0;
    for (unsigned i = 0; i < eh->phnum; ++i) {
        if (ph[i].type != 1) continue;
        if (ph[i].vaddr < lo) lo = ph[i].vaddr;
        if (ph[i].vaddr + ph[i].memsz > hi) hi = ph[i].vaddr + ph[i].memsz;
    }
    if (lo == UINT64_MAX) return -1;
    const uintptr_t base = (uintptr_t)eh - (uintptr_t)lo;
    const char *name = fallback;
    for (unsigned i = 0; i < eh->phnum; ++i) {
        if (ph[i].type != 2) continue;
        const struct elf_dyn *d = (const struct elf_dyn *)(base + ph[i].vaddr);
        uint64_t soname = 0, strtab = 0;
        for (unsigned k = 0; k < 512 && d[k].tag; ++k) {
            if (d[k].tag == 14) soname = d[k].val;
            if (d[k].tag == 5) strtab = d[k].val;
        }
        if (strtab && soname) {
            /* d_ptr is a link-time address in some loaders and a relocated one in others */
            const char *str = (const char *)(strtab >= base ? strtab : base + strtab);
            if ((uintptr_t)str >= base && (uintptr_t)str < base + hi) name = str + soname;
        }
    }
    ps5wl_census_module(name ? name : "?", base, base + (uintptr_t)hi);
    return 0;
}

/* Every object the dynamic loader lists (dl_iterate_phdr: the load bias and the PT_LOAD segments, which a loader that does not map the ELF header at
 * __ehdr_start still provides: no module was ever registered through ps5wl_census_module_from_elf on the console, so every heap-module row was "other" and every
 * site and fatal frame a raw address).  Not for a signal handler or an allocation hook: the loader walk takes its own lock.  Objects already in the table (by base)
 * are skipped; the SDK's own libraries (libSce*, libkernel) are left out so the 64 slots hold the executable and the Mesa and Vulkan objects.  Returns the
 * number of modules the table gained. */
struct loader_walk {
    unsigned added;
};
/* The GNU build id of a loaded object: the PT_NOTE segments' NT_GNU_BUILD_ID note.  Offsets in a sampler line (module+0xoff) only mean something against the exact build, and a
 * log carried no way to tell which release's unstripped objects to use: a readout against the wrong build names plausible functions (pf189 symbols on a pf184 run put a
 * descriptor update in vkr_context_create_resource).  Best effort, bounded by each note segment; 0 bytes when the loader maps no notes. */
static unsigned loader_build_id(const struct dl_phdr_info *info, unsigned char out[20])
{
    for (unsigned i = 0; i < info->dlpi_phnum; ++i) {
        if (info->dlpi_phdr[i].p_type != 4) continue;
        const unsigned char *p = (const unsigned char *)((uintptr_t)info->dlpi_addr + (uintptr_t)info->dlpi_phdr[i].p_vaddr);
        const unsigned char *end = p + (uintptr_t)info->dlpi_phdr[i].p_memsz;
        while ((size_t)(end - p) >= 12) {
            uint32_t namesz, descsz, type;
            memcpy(&namesz, p, 4);
            memcpy(&descsz, p + 4, 4);
            memcpy(&type, p + 8, 4);
            const size_t name_len = ((size_t)namesz + 3u) & ~(size_t)3u, desc_len = ((size_t)descsz + 3u) & ~(size_t)3u;
            if (name_len > (size_t)(end - p) - 12 || desc_len > (size_t)(end - p) - 12 - name_len) break;
            if (type == 3 && namesz == 4 && !memcmp(p + 12, "GNU", 4) && descsz && descsz <= 20) {
                memcpy(out, p + 12 + name_len, descsz);
                return descsz;
            }
            p += 12 + name_len + desc_len;
        }
    }
    return 0;
}

static int loader_module(struct dl_phdr_info *info, size_t size, void *data)
{
    (void)size;
    struct loader_walk *walk = data;
    uintptr_t lo = UINTPTR_MAX, hi = 0;
    for (unsigned i = 0; i < info->dlpi_phnum; ++i) {
        if (info->dlpi_phdr[i].p_type != 1) continue;
        const uintptr_t start = (uintptr_t)info->dlpi_addr + (uintptr_t)info->dlpi_phdr[i].p_vaddr;
        const uintptr_t end = start + (uintptr_t)info->dlpi_phdr[i].p_memsz;
        if (start < lo) lo = start;
        if (end > hi) hi = end;
    }
    if (lo == UINTPTR_MAX) return 0;
    const char *name = info->dlpi_name && info->dlpi_name[0] ? info->dlpi_name : "ps5wl";
    for (const char *p = name; *p; ++p)
        if (*p == '/') name = p + 1;
    if (!strncmp(name, "libSce", 6) || !strncmp(name, "libkernel", 9)) return 0;
    const unsigned before = atomic_load_explicit(&module_count, memory_order_acquire);
    unsigned char id[20];
    const unsigned id_len = loader_build_id(info, id);
    module_add(name, lo, hi, id, id_len);
    if (atomic_load_explicit(&module_count, memory_order_acquire) != before) walk->added++;
    return 0;
}
#pragma weak dl_iterate_phdr
unsigned ps5wl_census_modules_from_loader(void)
{
    struct loader_walk walk = { 0 };
    if (dl_iterate_phdr) dl_iterate_phdr(loader_module, &walk);
    return walk.added;
}

int ps5wl_census_pc_module(uintptr_t pc, const char **name, uintptr_t *offset)
{
    const unsigned mc = atomic_load_explicit(&module_count, memory_order_acquire);
    for (unsigned i = 0; i < mc; ++i)
        if (pc >= modules[i].base && pc < modules[i].end) {
            *name = modules[i].name;
            *offset = pc - modules[i].base;
            return 1;
        }
    return 0;
}

#if PS5WL_ALLOC_CENSUS
/* ---- report ---- */

static int module_resolve(uintptr_t pc, char *out, size_t n)
{
    const char *name;
    uintptr_t offset;
    if (!ps5wl_census_pc_module(pc, &name, &offset)) return 0;
    snprintf(out, n, "%s+0x%llx", name, (unsigned long long)offset);
    return 1;
}

struct pick {
    uint32_t site;
    uint64_t key;
};

static void pick_insert(struct pick *top, unsigned n, uint32_t site, uint64_t key)
{
    if (!key || key <= top[n - 1].key) return;
    unsigned r = 0;
    while (r + 1 < n && key <= top[r].key) ++r;
    for (unsigned j = n - 1; j > r; --j) top[j] = top[j - 1];
    top[r] = (struct pick){site, key};
}

struct line_ctx {
    ps5wl_census_emit_fn emit;
    void *ctx;
    ps5wl_census_resolve_fn resolve;
    unsigned lines;
};

static void out(struct line_ctx *c, const char *line)
{
    c->emit(c->ctx, line);
    c->lines++;
}

static void pc_text(struct line_ctx *c, uintptr_t pc, char *buf, size_t n)
{
    if (!pc) { snprintf(buf, n, "-"); return; }
    if (c->resolve && c->resolve(c->ctx, pc, buf, n)) return;
    if (module_resolve(pc, buf, n)) return;
    snprintf(buf, n, "0x%llx", (unsigned long long)pc);
}

static void emit_site(struct line_ctx *c, const char *what, unsigned rank, uint32_t si, uint64_t key)
{
    struct site *s = &sites[si];
    char p0[200], p1[200], p2[200], cls[160], line[900];
    pc_text(c, s->pcs[0], p0, sizeof(p0));
    pc_text(c, s->pcs[1], p1, sizeof(p1));
    pc_text(c, s->pcs[2], p2, sizeof(p2));
    /* the two heaviest live size classes of the site */
    unsigned best = PS5WL_CENSUS_CLASSES, second = PS5WL_CENSUS_CLASSES;
    unsigned bn = 0, sn = 0;
    for (unsigned k = 0; k < PS5WL_CENSUS_CLASSES; ++k) {
        const unsigned v = atomic_load_explicit(&s->cls_live[k], RELAXED);
        if (v > bn) { second = best; sn = bn; best = k; bn = v; }
        else if (v > sn) { second = k; sn = v; }
    }
    int w = snprintf(cls, sizeof(cls), "-");
    if (best < PS5WL_CENSUS_CLASSES) w = snprintf(cls, sizeof(cls), "c%u:%u", best, bn);
    if (second < PS5WL_CENSUS_CLASSES && w > 0 && (size_t)w < sizeof(cls)) snprintf(cls + w, sizeof(cls) - (size_t)w, ",c%u:%u", second, sn);
    snprintf(line, sizeof(line),
             "census: %s rank=%u kind=%s key=%llu live_n=%llu live_bytes=%llu alloc_n=%llu free_n=%llu xfree_n=%llu xfree_bytes=%llu classes=%s pc0=%s pc1=%s pc2=%s",
             what, rank, s->kind ? "mmap" : "heap", (unsigned long long)key,
             (unsigned long long)atomic_load_explicit(&s->live_n, RELAXED), (unsigned long long)atomic_load_explicit(&s->live_bytes, RELAXED),
             (unsigned long long)atomic_load_explicit(&s->alloc_n, RELAXED), (unsigned long long)atomic_load_explicit(&s->free_n, RELAXED),
             (unsigned long long)atomic_load_explicit(&s->xfree_n, RELAXED), (unsigned long long)atomic_load_explicit(&s->xfree_bytes, RELAXED),
             cls, p0, p1, p2);
    out(c, line);
}

void ps5wl_census_totals(struct ps5wl_census_totals *t)
{
    memset(t, 0, sizeof(*t));
    for (unsigned i = 0; i < SITES; ++i) {
        struct site *s = &sites[i];
        if (atomic_load_explicit(&s->state, memory_order_acquire) != 2) continue;
        t->sites_used++;
        if (s->kind) {
            t->map_live_n += atomic_load_explicit(&s->live_n, RELAXED);
            t->map_live_bytes += atomic_load_explicit(&s->live_bytes, RELAXED);
        } else {
            t->live_n += atomic_load_explicit(&s->live_n, RELAXED);
            t->live_bytes += atomic_load_explicit(&s->live_bytes, RELAXED);
            t->alloc_n += atomic_load_explicit(&s->alloc_n, RELAXED);
            t->alloc_bytes += atomic_load_explicit(&s->alloc_bytes, RELAXED);
            t->free_n += atomic_load_explicit(&s->free_n, RELAXED);
            t->free_bytes += atomic_load_explicit(&s->free_bytes, RELAXED);
        }
    }
    t->missed_lock = atomic_load_explicit(&missed_lock, RELAXED);
    t->table_full = atomic_load_explicit(&table_full, RELAXED);
    t->site_full = atomic_load_explicit(&site_full, RELAXED);
    t->unmatched_free = atomic_load_explicit(&unmatched_free, RELAXED);
    t->replaced = atomic_load_explicit(&replaced, RELAXED);
    t->xfree_n = atomic_load_explicit(&xfree_n, RELAXED);
    t->xfree_bytes = atomic_load_explicit(&xfree_bytes, RELAXED);
    t->live_peak = atomic_load_explicit(&heap_peak, RELAXED);
    t->thread_slots_full = atomic_load_explicit(&tslot_full, RELAXED);
    for (unsigned i = 0; i < THREADS; ++i)
        if (atomic_load_explicit(&tslots[i].key, RELAXED)) t->thread_slots_used++;
}

int ps5wl_census_site_live(const uintptr_t pcs[PS5WL_CENSUS_DEPTH], int map, uint64_t *live_n, uint64_t *live_bytes, uint64_t *alloc_n, uint64_t *free_n)
{
    for (unsigned i = 0; i < SITES; ++i) {
        struct site *s = &sites[i];
        if (atomic_load_explicit(&s->state, memory_order_acquire) != 2) continue;
        if (s->kind != (map ? 1u : 0u) || s->pcs[0] != pcs[0] || s->pcs[1] != pcs[1] || s->pcs[2] != pcs[2]) continue;
        if (live_n) *live_n = atomic_load_explicit(&s->live_n, RELAXED);
        if (live_bytes) *live_bytes = atomic_load_explicit(&s->live_bytes, RELAXED);
        if (alloc_n) *alloc_n = atomic_load_explicit(&s->alloc_n, RELAXED);
        if (free_n) *free_n = atomic_load_explicit(&s->free_n, RELAXED);
        return 1;
    }
    return 0;
}

/* ---- per-thread ledger readers and owner tags ---- */

void ps5wl_census_thread_set(unsigned owner, unsigned role)
{
    const uint32_t tag = thread_tag();
    if (!tag) return;
    atomic_store_explicit(&tslots[tag - 1u].owner, owner, RELAXED);
    if (role) atomic_store_explicit(&tslots[tag - 1u].role, role, RELAXED);
}

unsigned ps5wl_census_thread_owner(void)
{
    const uint32_t tag = thread_tag();
    return tag ? atomic_load_explicit(&tslots[tag - 1u].owner, RELAXED) : 0;
}

/* The calling thread is ending (gpud_threads.c, the pthread_create wrapper): see thread_tag.  Looks the slot up, never claims one. */
void ps5wl_census_thread_exit(void)
{
    const uintptr_t me = (uintptr_t)pthread_self();
    const uint64_t h = mix((uint64_t)me);
    for (unsigned n = 0; n < THREAD_PROBES; ++n) {
        struct tslot *t = &tslots[(unsigned)((h + n) & (THREADS - 1u))];
        const uintptr_t k = atomic_load_explicit(&t->key, RELAXED);
        if (k == 0) return;
        if (k != me) continue;
        if ((long long)atomic_load_explicit(&t->live, RELAXED) == 0)
            slot_zero(t);                                           /* nothing outstanding: a clean orphan, no row, recycled by the next claim */
        atomic_store_explicit(&t->key, me | ORPHAN_BIT, memory_order_release);   /* never 0: a probe chain must not get a gap */
        return;
    }
}

static uint64_t nonneg(uint64_t v) { return (int64_t)v < 0 ? 0 : v; }   /* a free can be counted a moment before its allocation */

unsigned ps5wl_census_threads(struct ps5wl_census_thread_row *rows, unsigned max)
{
    unsigned n = 0;
    for (unsigned i = 0; i < THREADS && n < max; ++i) {
        struct tslot *t = &tslots[i];
        const uintptr_t key = atomic_load_explicit(&t->key, RELAXED);
        if (!key || !atomic_load_explicit(&t->alloc_n, RELAXED)) continue;
        rows[n++] = (struct ps5wl_census_thread_row){
            .slot = i, .key = key,
            .owner = atomic_load_explicit(&t->owner, RELAXED), .role = atomic_load_explicit(&t->role, RELAXED),
            .dead = (key & ORPHAN_BIT) != 0, .live = nonneg(atomic_load_explicit(&t->live, RELAXED)), .peak = atomic_load_explicit(&t->peak, RELAXED),
            .alloc_n = atomic_load_explicit(&t->alloc_n, RELAXED), .alloc_bytes = atomic_load_explicit(&t->alloc_bytes, RELAXED),
            .free_n = atomic_load_explicit(&t->free_n, RELAXED), .xfree_bytes = atomic_load_explicit(&t->xfree_bytes, RELAXED),
        };
    }
    return n;
}

/* module index of pc (modules[] order), or module_count when none holds it */
static unsigned module_index(uintptr_t pc)
{
    const unsigned mc = atomic_load_explicit(&module_count, memory_order_acquire);
    for (unsigned i = 0; i < mc; ++i)
        if (pc >= modules[i].base && pc < modules[i].end) return i;
    return mc;
}

unsigned ps5wl_census_modules_live(struct ps5wl_census_module_row *rows, unsigned max)
{
    const unsigned mc = atomic_load_explicit(&module_count, memory_order_acquire);
    if (max < mc + 1u) return 0;
    memset(rows, 0, (mc + 1u) * sizeof(*rows));
    for (unsigned i = 0; i < mc; ++i) {
        memcpy(rows[i].name, modules[i].name, sizeof(rows[i].name));
        rows[i].name[sizeof(rows[i].name) - 1u] = '\0';
    }
    snprintf(rows[mc].name, sizeof(rows[mc].name), "other");
    for (unsigned i = 0; i < SITES; ++i) {
        struct site *s = &sites[i];
        if (atomic_load_explicit(&s->state, memory_order_acquire) != 2 || s->kind) continue;
        struct ps5wl_census_module_row *r = &rows[module_index(s->pcs[0])];
        r->live_n += nonneg(atomic_load_explicit(&s->live_n, RELAXED));
        r->live_bytes += nonneg(atomic_load_explicit(&s->live_bytes, RELAXED));
        r->alloc_n += atomic_load_explicit(&s->alloc_n, RELAXED);
    }
    return mc + 1u;
}

unsigned ps5wl_census_top_sites(struct ps5wl_census_site_row *rows, unsigned top_n)
{
    if (top_n > 32) top_n = 32;
    if (!top_n) return 0;
    struct pick top[32];
    memset(top, 0, sizeof(top));
    for (unsigned i = 0; i < SITES; ++i) {
        struct site *s = &sites[i];
        if (atomic_load_explicit(&s->state, memory_order_acquire) != 2 || s->kind) continue;
        pick_insert(top, top_n, i, nonneg(atomic_load_explicit(&s->live_bytes, RELAXED)));
    }
    unsigned n = 0;
    for (; n < top_n && top[n].key; ++n) {
        struct site *s = &sites[top[n].site];
        const unsigned m0 = module_index(s->pcs[0]), m1 = module_index(s->pcs[1]);
        const unsigned mc = atomic_load_explicit(&module_count, memory_order_acquire);
        rows[n] = (struct ps5wl_census_site_row){
            .mod0 = m0 < mc ? m0 : 0xffffu, .mod1 = m1 < mc ? m1 : 0xffffu,
            .off0 = m0 < mc ? s->pcs[0] - modules[m0].base : s->pcs[0], .off1 = m1 < mc ? s->pcs[1] - modules[m1].base : s->pcs[1],
            .live_n = nonneg(atomic_load_explicit(&s->live_n, RELAXED)), .live_bytes = top[n].key,
            .alloc_n = atomic_load_explicit(&s->alloc_n, RELAXED),
        };
    }
    return n;
}

unsigned ps5wl_census_report(ps5wl_census_emit_fn emit, void *ctx, ps5wl_census_resolve_fn resolve, unsigned top_n)
{
    if (top_n > 32) top_n = 32;
    if (!top_n) top_n = 1;
    if (atomic_flag_test_and_set_explicit(&reporting, memory_order_acquire)) return 0;
    struct line_ctx c = {emit, ctx, resolve, 0};
    struct pick by_live[32], by_growth[32], by_churn[32], by_xfree[32];
    memset(by_live, 0, sizeof(by_live));
    memset(by_growth, 0, sizeof(by_growth));
    memset(by_churn, 0, sizeof(by_churn));
    memset(by_xfree, 0, sizeof(by_xfree));
    struct ps5wl_census_totals t;
    ps5wl_census_totals(&t);
    unsigned heap_entries = 0;
    for (unsigned i = 0; i < SHARDS; ++i) heap_entries += shards[i].count;   /* racy read, diagnostics */
    for (unsigned i = 0; i < SITES; ++i) {
        struct site *s = &sites[i];
        if (atomic_load_explicit(&s->state, memory_order_acquire) != 2) continue;
        const uint64_t lb = atomic_load_explicit(&s->live_bytes, RELAXED);
        const uint64_t an = atomic_load_explicit(&s->alloc_n, RELAXED);
        pick_insert(by_live, top_n, i, lb);
        pick_insert(by_growth, top_n, i, lb > s->prev_live_bytes ? lb - s->prev_live_bytes : 0);
        pick_insert(by_churn, top_n, i, an > s->prev_alloc_n ? an - s->prev_alloc_n : 0);
        const uint64_t xb = atomic_load_explicit(&s->xfree_bytes, RELAXED);
        pick_insert(by_xfree, top_n, i, xb > s->prev_xfree_bytes ? xb - s->prev_xfree_bytes : 0);
        s->prev_live_bytes = lb;
        s->prev_alloc_n = an;
        s->prev_xfree_bytes = xb;
    }
    char line[1024];
    snprintf(line, sizeof(line),
             "census: totals heap_live_n=%llu heap_live_bytes=%llu heap_alloc_n=%llu heap_alloc_bytes=%llu heap_free_n=%llu heap_free_bytes=%llu "
             "map_live_n=%llu map_live_bytes=%llu sites=%llu/%u heap_entries=%u/%u missed_lock=%llu table_full=%llu site_full=%llu unmatched_free=%llu replaced=%llu "
             "xfree_n=%llu xfree_bytes=%llu scope=hooked_callers_only(libc_internal_mmaps_invisible) bytes=malloc_usable_size",
             (unsigned long long)t.live_n, (unsigned long long)t.live_bytes, (unsigned long long)t.alloc_n, (unsigned long long)t.alloc_bytes,
             (unsigned long long)t.free_n, (unsigned long long)t.free_bytes, (unsigned long long)t.map_live_n, (unsigned long long)t.map_live_bytes,
             (unsigned long long)t.sites_used, SITES, heap_entries, SHARDS * SHARD_FULL_AT,
             (unsigned long long)t.missed_lock, (unsigned long long)t.table_full, (unsigned long long)t.site_full,
             (unsigned long long)t.unmatched_free, (unsigned long long)t.replaced, (unsigned long long)t.xfree_n, (unsigned long long)t.xfree_bytes);
    out(&c, line);
    /* live size-class histogram: class k holds usable sizes in [2^(k-1), 2^k) */
    int w = snprintf(line, sizeof(line), "census: live-classes");
    for (unsigned k = 0; k < PS5WL_CENSUS_CLASSES && (size_t)w < sizeof(line) - 64; ++k) {
        const long long n = (long long)atomic_load_explicit(&classes[k].n, RELAXED);
        const long long b = (long long)atomic_load_explicit(&classes[k].bytes, RELAXED);
        if (n > 0) w += snprintf(line + w, sizeof(line) - (size_t)w, " c%u=%lld/%lldK", k, n, b >> 10);
    }
    out(&c, line);
    /* cross-thread frees by size class, cumulative: count/KiB per class (same classes as live-classes) */
    w = snprintf(line, sizeof(line), "census: xfree-classes");
    for (unsigned k = 0; k < PS5WL_CENSUS_CLASSES && (size_t)w < sizeof(line) - 64; ++k) {
        const unsigned long long n = atomic_load_explicit(&xclasses[k].n, RELAXED);
        const unsigned long long b = atomic_load_explicit(&xclasses[k].bytes, RELAXED);
        if (n > 0) w += snprintf(line + w, sizeof(line) - (size_t)w, " c%u=%llu/%lluK", k, n, b >> 10);
    }
    out(&c, line);
    for (unsigned r = 0; r < top_n && by_live[r].key; ++r) emit_site(&c, "top-live", r + 1, by_live[r].site, by_live[r].key);
    for (unsigned r = 0; r < top_n && by_growth[r].key; ++r) emit_site(&c, "top-growth", r + 1, by_growth[r].site, by_growth[r].key);
    for (unsigned r = 0; r < top_n && by_churn[r].key; ++r) emit_site(&c, "top-churn", r + 1, by_churn[r].site, by_churn[r].key);
    /* cross-thread frees since the previous report (bytes): an allocator that keeps a block freed by another thread for that thread
     * retains these */
    for (unsigned r = 0; r < top_n && by_xfree[r].key; ++r) emit_site(&c, "top-xfree", r + 1, by_xfree[r].site, by_xfree[r].key);
    const unsigned lines = c.lines;
    atomic_flag_clear_explicit(&reporting, memory_order_release);
    return lines;
}

void ps5wl_census_reset(void)
{
    memset(shards, 0, sizeof(shards));
    memset(sites, 0, sizeof(sites));
    memset(segs, 0, sizeof(segs));
    memset(classes, 0, sizeof(classes));
    memset(xclasses, 0, sizeof(xclasses));
    memset(tslots, 0, sizeof(tslots));
    atomic_store(&heap_live, 0);
    atomic_store(&heap_peak, 0);
    atomic_store(&tslot_full, 0);
    atomic_store(&missed_lock, 0);
    atomic_store(&table_full, 0);
    atomic_store(&site_full, 0);
    atomic_store(&unmatched_free, 0);
    atomic_store(&replaced, 0);
    atomic_store(&xfree_n, 0);
    atomic_store(&xfree_bytes, 0);
}
#endif /* PS5WL_ALLOC_CENSUS */
