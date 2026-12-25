/* SPDX-License-Identifier: MIT */
#ifndef PS5WL_GPUD_GUEST_VA_H
#define PS5WL_GPUD_GUEST_VA_H
/* The addresses guest pages are mapped at.  Included by gpud_guest.c alone, after its mapping backend.
 *
 * A game reads memory it has just freed, and past the end of what it allocated (Shadow of the Tomb Raider: 0xFF000 into a 704 KiB texture
 * allocation, and freed buffers in the submission after the free).  On Linux amdgpu answers such an access from a dummy page.  On the PS5 it is a
 * protection fault that stops the GPU for good.  So no address near a mapping is ever without memory: a slab is backed by the backend's spare
 * block (be_unmap with keep) from its first block to one block beyond the highest mapping, mappings replace the spare block and it replaces them
 * again.  Mesa's patches 0094 and 0095 do the same for the memory RADV places itself. */
#define VA_UNIT (UINT64_C(64) << 10)                /* the alignment of every tiled image layout of this GPU */
#define VA_BLOCK (UINT64_C(2) << 20)                /* what one page-table page maps, or one large leaf instead of it */
#define VA_BLOCK_UNITS (VA_BLOCK / VA_UNIT)
#define VA_SLAB (UINT64_C(8) << 30)                 /* a mapping never crosses slabs; the largest allocation a game is offered is 4 GiB */
#define VA_UNITS (VA_SLAB / VA_UNIT)
#define VA_SLABS 4u                                 /* 32 GiB of addresses for at most 12 GiB of pages: the console's kernel backs no more than that for one title */

static pthread_mutex_t va_lock = PTHREAD_MUTEX_INITIALIZER;
static struct va_slab {
    uint8_t *base;
    uint64_t *used;     /* a bit per unit */
    uint64_t grown;     /* units backed so far: whole blocks from the start of the slab */
} va_slabs[VA_SLABS];

static void va_mark(uint64_t *used, uint64_t first, uint64_t end, bool on)
{
    while (first < end) {
        const unsigned bit = first % 64;
        const uint64_t n = end - first < 64 - bit ? end - first : 64 - bit;
        const uint64_t mask = (n == 64 ? ~UINT64_C(0) : (UINT64_C(1) << n) - 1) << bit;
        if (on) used[first / 64] |= mask;
        else used[first / 64] &= ~mask;
        first += n;
    }
}

/* The last used unit in [from, to), or `to` when there is none. */
static uint64_t va_last_used(const uint64_t *used, uint64_t from, uint64_t to)
{
    for (uint64_t end = to; end > from; ) {
        const uint64_t word = (end - 1) / 64, low = word * 64;
        uint64_t bits = used[word];
        if (end - low < 64) bits &= (UINT64_C(1) << (end - low)) - 1;
        if (from > low) bits &= ~UINT64_C(0) << (from - low);
        if (bits) return low + 63 - (unsigned)__builtin_clzll(bits);
        end = low;
    }
    return to;
}

/* The first fit, or UINT64_MAX.  The first and the last block of a slab are never given out. */
static uint64_t va_fit(const uint64_t *used, uint64_t need, uint64_t step)
{
    const uint64_t limit = VA_UNITS - VA_BLOCK_UNITS;
    for (uint64_t at = VA_BLOCK_UNITS; at + need <= limit; ) {
        if (!(at % 64) && !~used[at / 64]) {
            at += 64;
            continue;
        }
        const uint64_t blocked = va_last_used(used, at, at + need);
        if (blocked == at + need) return at;
        at = (blocked + step) / step * step;
    }
    return UINT64_MAX;
}

/* Addresses that maps no larger than GPUD_GUEST_PROMISE_MAX can still take beyond what the slabs have grown to.  Called with va_lock held. */
static uint64_t va_left(void)
{
    uint64_t left = 0;
    for (unsigned i = 0; i < VA_SLABS; i++) {
        const uint64_t taken = va_slabs[i].grown * VA_UNIT + 2 * VA_BLOCK + GPUD_GUEST_PROMISE_MAX;
        if (taken < VA_SLAB) left += VA_SLAB - taken;
    }
    return left;
}

/* An address range for a mapping of `bytes`, the spare block behind it and around it.  align: VA_UNIT or VA_BLOCK.  own_room: the part of the promised
 * room this mapping may use.  0 or errno. */
static int va_take(uint64_t bytes, uint64_t align, uint64_t own_room, void **va)
{
    const uint64_t need = (bytes + VA_UNIT - 1) / VA_UNIT;
    int rc = ENOMEM;
    pthread_mutex_lock(&va_lock);
    for (unsigned i = 0; i < VA_SLABS && need <= VA_UNITS - 2 * VA_BLOCK_UNITS; i++) {
        struct va_slab *s = &va_slabs[i];
        if (!s->used && !(s->used = calloc(VA_UNITS / 64, sizeof(*s->used)))) break;
        if (!s->base) {
            void *base = NULL;
            rc = be_reserve(VA_SLAB, VA_BLOCK, &base);
            if (rc) break;
            s->base = base;
            rc = ENOMEM;
        }
        const uint64_t at = va_fit(s->used, need, align / VA_UNIT);
        if (at == UINT64_MAX) continue;
        const uint64_t end = (at + need + VA_BLOCK_UNITS - 1) / VA_BLOCK_UNITS * VA_BLOCK_UNITS + VA_BLOCK_UNITS;
        if (end > s->grown) {
            const uint64_t more = (end - s->grown) * VA_UNIT;
            if (!room_beside(more, own_room) || be_unmap(s->base + s->grown * VA_UNIT, more, true)) break;
            s->grown = end;
        }
        va_mark(s->used, at, at + need, true);
        *va = s->base + at * VA_UNIT;
        rc = 0;
        break;
    }
    pthread_mutex_unlock(&va_lock);
    return rc;
}

/* The pages of a va_take range go, the spare block takes their place, and the addresses are free again.  An errno: the pages may still be
 * mapped, and the addresses are never used again. */
static int va_give(void *va, uint64_t bytes)
{
    struct va_slab *s = va_slabs;
    while ((uintptr_t)va - (uintptr_t)s->base >= VA_SLAB) s++;
    const uint64_t first = (uint64_t)((uint8_t *)va - s->base) / VA_UNIT, end = first + (bytes + VA_UNIT - 1) / VA_UNIT;
    uint64_t from = first / VA_BLOCK_UNITS * VA_BLOCK_UNITS, to = (end + VA_BLOCK_UNITS - 1) / VA_BLOCK_UNITS * VA_BLOCK_UNITS;
    /* A block nothing else lies in is replaced whole: one large leaf, and its page-table page goes back to the system's pool. */
    pthread_mutex_lock(&va_lock);
    if (va_last_used(s->used, from, first) != first) from = first;
    if (va_last_used(s->used, end, to) != to) to = end;
    va_mark(s->used, from, to, true);
    pthread_mutex_unlock(&va_lock);
    const int rc = be_unmap(s->base + from * VA_UNIT, (to - from) * VA_UNIT, true);
    if (rc) return rc;
    pthread_mutex_lock(&va_lock);
    va_mark(s->used, from, to, false);
    pthread_mutex_unlock(&va_lock);
    return 0;
}

#endif
