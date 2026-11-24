#include "ps5wl_vmcensus.h"

#include <stdio.h>
#include <string.h>

struct snap {
    uint64_t start, end;
    uint32_t prot;
};
static struct snap prev[PS5WL_VMCENSUS_MAX_ENTRIES];
static size_t prev_n;
static int have_prev;

#define CELLS 512u
struct cell {
    uint32_t sizeclass, prot, type, flags, has_path;   /* sizeclass: log2 of the span in bytes, 0 = empty cell marker */
    uint64_t n, bytes, resident;
};
static struct cell cells[CELLS];

#define PAIRS 128u
struct pair {
    uint32_t used, prot_a, prot_b, type_a, type_b, gapclass;
    uint64_t n;
};
static struct pair pairs[PAIRS];

static unsigned log2_of(uint64_t v)
{
    return v ? 63u - (unsigned)__builtin_clzll(v) : 0u;
}

static char prot_char(uint32_t p, char out[4])
{
    out[0] = p & 1 ? 'r' : '-';
    out[1] = p & 2 ? 'w' : '-';
    out[2] = p & 4 ? 'x' : '-';
    out[3] = 0;
    return out[0];
}

static struct cell *cell_of(uint32_t sc, uint32_t prot, uint32_t type, uint32_t flags, uint32_t has_path)
{
    unsigned h = (sc * 31u + prot * 7u + type * 131u + flags * 17u + has_path * 3u) % CELLS;
    for (unsigned n = 0; n < CELLS; ++n, h = (h + 1) % CELLS) {
        struct cell *c = &cells[h];
        if (!c->sizeclass) {
            *c = (struct cell){sc, prot, type, flags, has_path, 0, 0, 0};
            return c;
        }
        if (c->sizeclass == sc && c->prot == prot && c->type == type && c->flags == flags && c->has_path == has_path) return c;
    }
    return NULL;
}

static struct pair *pair_of(uint32_t pa, uint32_t pb, uint32_t ta, uint32_t tb, uint32_t gc)
{
    unsigned h = (pa * 5u + pb * 11u + ta * 131u + tb * 29u + gc * 3u) % PAIRS;
    for (unsigned n = 0; n < PAIRS; ++n, h = (h + 1) % PAIRS) {
        struct pair *p = &pairs[h];
        if (!p->used) {
            *p = (struct pair){1, pa, pb, ta, tb, gc, 0};
            return p;
        }
        if (p->prot_a == pa && p->prot_b == pb && p->type_a == ta && p->type_b == tb && p->gapclass == gc) return p;
    }
    return NULL;
}

static int was_present(uint64_t start)
{
    size_t lo = 0, hi = prev_n;
    while (lo < hi) {
        const size_t mid = (lo + hi) / 2;
        if (prev[mid].start < start) lo = mid + 1; else hi = mid;
    }
    return lo < prev_n && prev[lo].start == start;
}

/* gap classes: 0 adjacent (gap 0), 1 <= 64 KiB, 2 <= 1 MiB, 3 <= 64 MiB, 4 beyond */
static unsigned gap_class(uint64_t gap)
{
    return gap == 0 ? 0 : gap <= (64u << 10) ? 1 : gap <= (1u << 20) ? 2 : gap <= (64u << 20) ? 3 : 4;
}

unsigned ps5wl_vmcensus_report(const struct ps5wl_vm_entry *e, size_t n, uint64_t page_size, unsigned dump_n,
                               ps5wl_vmcensus_emit_fn emit, void *ctx)
{
    (void)page_size;
    unsigned lines = 0;
    char line[700];
    if (n > PS5WL_VMCENSUS_MAX_ENTRIES) n = PS5WL_VMCENSUS_MAX_ENTRIES;
    if (dump_n > 64) dump_n = 64;
    memset(cells, 0, sizeof(cells));
    memset(pairs, 0, sizeof(pairs));
    uint64_t gaps[5] = {0}, bytes_total = 0, new_n = 0, new_bytes = 0;
    uint64_t adjacent_diff = 0, adjacent_same = 0;
    for (size_t i = 0; i < n; ++i) {
        const uint64_t span = e[i].end - e[i].start;
        bytes_total += span;
        struct cell *c = cell_of(log2_of(span) + 1u, e[i].prot, e[i].type, e[i].flags, e[i].has_path);
        if (c) {
            c->n++;
            c->bytes += span;
            c->resident += e[i].resident_bytes;
        }
        if (have_prev && !was_present(e[i].start)) {
            new_n++;
            new_bytes += span;
        }
        if (i) {
            const uint64_t gap = e[i].start >= e[i - 1].end ? e[i].start - e[i - 1].end : 0;
            const unsigned gc = gap_class(gap);
            gaps[gc]++;
            if (gc == 0) {
                const int same = e[i].prot == e[i - 1].prot && e[i].max_prot == e[i - 1].max_prot && e[i].type == e[i - 1].type &&
                                 e[i].flags == e[i - 1].flags && e[i].has_path == e[i - 1].has_path;
                if (same) adjacent_same++; else adjacent_diff++;
                struct pair *p = pair_of(e[i - 1].prot, e[i].prot, e[i - 1].type, e[i].type, 0);
                if (p) p->n++;
            }
        }
    }
    snprintf(line, sizeof(line),
             "vmcensus: entries=%zu bytes=%llu new_since_last=%s%llu new_bytes=%llu gaps(adjacent/<=64K/<=1M/<=64M/more)=%llu/%llu/%llu/%llu/%llu "
             "adjacent_same_attrs=%llu adjacent_different_attrs=%llu",
             n, (unsigned long long)bytes_total, have_prev ? "" : "(first sample) ", (unsigned long long)new_n, (unsigned long long)new_bytes,
             (unsigned long long)gaps[0], (unsigned long long)gaps[1], (unsigned long long)gaps[2], (unsigned long long)gaps[3],
             (unsigned long long)gaps[4], (unsigned long long)adjacent_same, (unsigned long long)adjacent_diff);
    emit(ctx, line); lines++;

    /* top cells by entry count */
    for (unsigned r = 0; r < 16; ++r) {
        struct cell *best = NULL;
        for (unsigned k = 0; k < CELLS; ++k)
            if (cells[k].sizeclass && cells[k].n && (!best || cells[k].n > best->n)) best = &cells[k];
        if (!best) break;
        char pr[4];
        prot_char(best->prot, pr);
        snprintf(line, sizeof(line), "vmcensus: cell rank=%u span=[%lluK,%lluK) prot=%s type=%u flags=0x%x path=%u entries=%llu bytes=%llu resident=%llu",
                 r + 1, (unsigned long long)((1ull << (best->sizeclass - 1)) >> 10), (unsigned long long)((1ull << best->sizeclass) >> 10), pr,
                 best->type, best->flags, best->has_path, (unsigned long long)best->n, (unsigned long long)best->bytes,
                 (unsigned long long)best->resident);
        emit(ctx, line); lines++;
        best->n = 0;
    }
    /* adjacent runs of entries by (prot, prot) and (type, type): what keeps neighbours from merging */
    for (unsigned r = 0; r < 12; ++r) {
        struct pair *best = NULL;
        for (unsigned k = 0; k < PAIRS; ++k)
            if (pairs[k].used && pairs[k].n && (!best || pairs[k].n > best->n)) best = &pairs[k];
        if (!best) break;
        char a[4], b[4];
        prot_char(best->prot_a, a);
        prot_char(best->prot_b, b);
        snprintf(line, sizeof(line), "vmcensus: adjacent-pair rank=%u prot=%s->%s type=%u->%u count=%llu", r + 1, a, b, best->type_a, best->type_b,
                 (unsigned long long)best->n);
        emit(ctx, line); lines++;
        best->n = 0;
    }
    /* the newest entries (highest addresses among those not present in the previous sample) */
    if (have_prev && dump_n) {
        unsigned shown = 0;
        for (size_t k = n; k-- > 0 && shown < dump_n;) {
            if (was_present(e[k].start)) continue;
            char pr[4], mp[4];
            prot_char(e[k].prot, pr);
            prot_char(e[k].max_prot, mp);
            const uint64_t before = k && e[k].start >= e[k - 1].end ? e[k].start - e[k - 1].end : 0;
            const uint64_t after = k + 1 < n && e[k + 1].start >= e[k].end ? e[k + 1].start - e[k].end : 0;
            snprintf(line, sizeof(line),
                     "vmcensus: new start=0x%llx end=0x%llx len=%llu prot=%s max=%s type=%u flags=0x%x offset=0x%llx resident=%llu private=%llu path=%u refs=%u shadows=%u "
                     "gap_before=%llu(prev prot=%u type=%u) gap_after=%llu(next prot=%u type=%u)",
                     (unsigned long long)e[k].start, (unsigned long long)e[k].end, (unsigned long long)(e[k].end - e[k].start), pr, mp, e[k].type,
                     e[k].flags, (unsigned long long)e[k].offset, (unsigned long long)e[k].resident_bytes,
                     (unsigned long long)e[k].private_bytes, e[k].has_path, e[k].ref_count, e[k].shadow_count,
                     (unsigned long long)before, k ? e[k - 1].prot : 0, k ? e[k - 1].type : 0, (unsigned long long)after,
                     k + 1 < n ? e[k + 1].prot : 0, k + 1 < n ? e[k + 1].type : 0);
            emit(ctx, line); lines++;
            shown++;
        }
    }
    for (size_t i = 0; i < n; ++i) prev[i] = (struct snap){e[i].start, e[i].end, e[i].prot};
    prev_n = n;
    have_prev = 1;
    return lines;
}

void ps5wl_vmcensus_reset(void)
{
    prev_n = 0;
    have_prev = 0;
}
