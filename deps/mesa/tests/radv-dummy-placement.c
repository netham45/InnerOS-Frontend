/* SPDX-License-Identifier: MIT */
/* Patch 0094/0095 host test: the device-memory placement logic (radv_ps5_platform.c: prepare, settle, drop, backfill, va_release, the slack
 * ledger, the placement paths) against a page-by-page model of the region.
 *
 *   gcc -std=gnu11 -O1 -Wall -Wextra -Wno-unused-function -I<mesa>/src/amd/vulkan/winsys/ps5 deps/mesa/tests/radv-dummy-placement.c -o radv-dummy-placement && ./radv-dummy-placement
 *
 * The model tracks every page of the region (16 KiB units: unmapped, a buffer's own, the granule dummy, the slack dummy) and checks, after every operation:
 *   I1  every page of a live buffer is that buffer's own, never the dummy;
 *   I2  a granule the allocator holds free is either all unmapped or all granule-dummy, and the bit says which;
 *   I3  a live buffer's granules hold, behind its end, only unmapped pages or the slack dummy the ledger accounts for.
 * Kernel semantics modelled: a FIXED map replaces whatever is in its range; a plain map at a hint is placed ELSEWHERE (not at the hint) when any page of
 * the range is mapped; munmap removes pages. Random failures are injected into the FIXED maps of backfill and slack. */
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "radv_ps5_dummy_slack.h"

#define GRANULES 40u
#define PPG (RADV_PS5_LARGE_BYTES / RADV_PS5_PAGE_BYTES)
#define BASE UINT64_C(0x4000000000)
enum { UN = 0, BUF, DUM, SLK };
static uint8_t kind[GRANULES * PPG];
static int32_t owner[GRANULES * PPG];
static uint8_t used[GRANULES];       /* allocator: granule taken */
static uint64_t bits;                /* 0094: granule backed by the dummy block (GRANULES <= 64) */
static unsigned fail_pct;
static unsigned long violations, failed_fixed, elsewhere, holes;

static bool rnd_fail(void) { return fail_pct && (unsigned)(rand() % 100) < fail_pct; }

/* ---- kernel model */
static void k_fixed(uint64_t off, uint64_t bytes, int k, int own) { for (uint64_t p = off / RADV_PS5_PAGE_BYTES; p < (off + bytes) / RADV_PS5_PAGE_BYTES; p++) { kind[p] = (uint8_t)k; owner[p] = own; } }
static void k_unmap(uint64_t off, uint64_t bytes) { k_fixed(off, bytes, UN, -1); }
static bool k_range_free(uint64_t off, uint64_t bytes) { for (uint64_t p = off / RADV_PS5_PAGE_BYTES; p < (off + bytes) / RADV_PS5_PAGE_BYTES; p++) if (kind[p] != UN) return false; return true; }

/* ---- allocator */
static uint32_t take(uint32_t n, uint32_t al) { for (uint32_t s = 0; s + n <= GRANULES; s += al ? al : 1) { bool ok = true; for (uint32_t i = 0; i < n; i++) ok &= !used[s + i]; if (ok) { memset(&used[s], 1, n); return s; } } return UINT32_MAX; }
static uint32_t take_top(uint32_t n, uint32_t al) { for (int64_t s = GRANULES - n; s >= 0; s--) { if (al && s % al) continue; bool ok = true; for (uint32_t i = 0; i < n; i++) ok &= !used[s + i]; if (ok) { memset(&used[s], 1, n); return (uint32_t)s; } } return UINT32_MAX; }
static void give(uint32_t f, uint32_t n) { for (uint32_t i = 0; i < n; i++) { assert(used[f + i]); used[f + i] = 0; } }

/* ---- the code under test, as in the patched radv_ps5_platform.c (kernel calls replaced by the model) */
static bool dummy_test(uint32_t g) { return (bits >> g) & 1; }
static void dummy_clear(uint32_t f, uint32_t n) { for (uint32_t i = f; i < f + n; i++) bits &= ~(UINT64_C(1) << i); }
static bool slack_map(void *c, uint64_t va, uint64_t bytes) { (void)c; if (rnd_fail()) { failed_fixed++; return false; } k_fixed(va - BASE, bytes, SLK, -1); return true; }
static void slack_unmap(void *c, uint64_t va, uint64_t bytes) { (void)c; k_unmap(va - BASE, bytes); }
static const struct radv_ps5_slack_ops sops = {.map = slack_map, .unmap = slack_unmap};
static uint8_t units[GRANULES];
static struct radv_ps5_slack ledger = {.units = units, .base = BASE, .granules = GRANULES};

static void backfill(uint32_t f, uint32_t n)
{
   bool ok = true;
   for (uint32_t i = 0; ok && i < n; i++) {
      if (rnd_fail()) { failed_fixed++; ok = false; break; }
      k_fixed((uint64_t)(f + i) * RADV_PS5_LARGE_BYTES, RADV_PS5_LARGE_BYTES, DUM, -1);
   }
   if (ok) { for (uint32_t i = f; i < f + n; i++) bits |= UINT64_C(1) << i; }
   else { k_unmap((uint64_t)f * RADV_PS5_LARGE_BYTES, (uint64_t)n * RADV_PS5_LARGE_BYTES); dummy_clear(f, n); holes++; }
}
static void drop(uint32_t f, uint32_t n) { for (uint32_t i = f; i < f + n; i++) if (dummy_test(i)) { k_unmap((uint64_t)i * RADV_PS5_LARGE_BYTES, RADV_PS5_LARGE_BYTES); dummy_clear(i, 1); } }
static bool prepare(uint32_t f, uint32_t n)
{
   radv_ps5_slack_drop(&ledger, &sops, f, n);
   uint32_t backed = 0;
   for (uint32_t i = f; i < f + n; i++) backed += dummy_test(i);
   if (backed == n) return true;
   if (backed) drop(f, n);
   return false;
}
static void settle(uint32_t f, uint32_t n, bool over, bool mapped) { if (!over) return; if (mapped) dummy_clear(f, n); else backfill(f, n); }
static void va_release(uint32_t f, uint32_t n) { radv_ps5_slack_drop(&ledger, &sops, f, n); backfill(f, n); give(f, n); }

/* ---- buffers */
struct bo { bool live; int id; uint32_t first, count; uint64_t bytes; bool elsewhere; };
static struct bo bos[64];
static int next_id = 1;

static void check(const char *what)
{
   for (unsigned i = 0; i < 64; i++) {
      struct bo *b = &bos[i];
      if (!b->live || b->elsewhere) continue;
      for (uint64_t p = 0; p < b->bytes / RADV_PS5_PAGE_BYTES; p++) {
         uint64_t q = (uint64_t)b->first * PPG + p;
         if (kind[q] != BUF || owner[q] != b->id) { violations++; if (violations < 6) printf("VIOLATION I1 after %s: buffer %d (granule %u, %llu bytes) page %llu is kind %d owner %d\n", what, b->id, b->first, (unsigned long long)b->bytes, (unsigned long long)p, kind[q], owner[q]); return; }
      }
      /* I3: the tail */
      for (uint64_t p = b->bytes / RADV_PS5_PAGE_BYTES; p < (uint64_t)b->count * PPG; p++) {
         uint64_t q = (uint64_t)b->first * PPG + p;
         if (kind[q] == BUF) { violations++; printf("VIOLATION I3 tail page of buffer %d is a buffer page\n", b->id); return; }
      }
   }
   for (uint32_t g = 0; g < GRANULES; g++) {
      if (used[g]) continue;
      unsigned dum = 0, un = 0;
      for (uint32_t p = 0; p < PPG; p++) { uint8_t k = kind[(uint64_t)g * PPG + p]; dum += k == DUM; un += k == UN; }
      if (dum != PPG && un != PPG) { violations++; if (violations < 6) printf("VIOLATION I2 after %s: free granule %u is mixed (dum=%u un=%u)\n", what, g, dum, un); return; }
      if (dum == PPG && !dummy_test(g)) { violations++; if (violations < 6) printf("VIOLATION I2 after %s: free granule %u all dummy but bit clear\n", what, g); return; }
      if (un == PPG && dummy_test(g)) { violations++; if (violations < 6) printf("VIOLATION I2 after %s: free granule %u unmapped but bit set\n", what, g); return; }
   }
}

static int new_bo(uint32_t f, uint32_t n, uint64_t bytes, bool elsewhere)
{
   for (unsigned i = 0; i < 64; i++) if (!bos[i].live) { bos[i] = (struct bo){true, next_id++, f, n, bytes, elsewhere}; return (int)i; }
   return -1;
}

/* radv_ps5_memory_alloc_bo */
static int alloc_bo(uint64_t bytes, uint32_t align_g, bool inject_fail)
{
   uint32_t n = (uint32_t)((bytes + RADV_PS5_LARGE_BYTES - 1) / RADV_PS5_LARGE_BYTES);
   uint32_t f = take(n, align_g);
   if (f == UINT32_MAX) return -1;
   const bool over = prepare(f, n);
   const uint64_t off = (uint64_t)f * RADV_PS5_LARGE_BYTES;
   bool result_ok = !inject_fail, at_hint = false;
   if (result_ok) {
      if (over) { k_fixed(off, bytes, BUF, next_id); at_hint = true; }
      else if (k_range_free(off, bytes)) { k_fixed(off, bytes, BUF, next_id); at_hint = true; }
      /* else: the kernel places it elsewhere (result 0, address != hint) */
   }
   settle(f, n, over, result_ok && at_hint);
   if (!result_ok || !at_hint) {          /* granules given back, the buffer lives elsewhere (or not at all) */
      give(f, n);
      if (!result_ok) return -1;
      elsewhere++;
      int i = new_bo(0, 0, bytes, true); bos[i].id = next_id++; return i;
   }
   int i = new_bo(f, n, bytes, false);
   assert(i >= 0);
   radv_ps5_slack_fill(&ledger, &sops, f, n, bytes);
   return i;
}

static void free_bo(int i)
{
   struct bo *b = &bos[i];
   if (b->elsewhere) { b->live = false; return; }
   k_unmap((uint64_t)b->first * RADV_PS5_LARGE_BYTES, b->bytes);
   va_release(b->first, b->count);
   b->live = false;
}

int main(int argc, char **argv)
{
   unsigned long iters = argc > 1 ? strtoul(argv[1], NULL, 10) : 200000;
   for (unsigned pct = 0; pct <= 4; pct += 2) {
      fail_pct = pct;
      memset(kind, 0, sizeof(kind)); memset(owner, 0xff, sizeof(owner)); memset(used, 0, sizeof(used)); memset(units, 0, sizeof(units)); memset(&ledger, 0, sizeof(ledger));
      ledger.units = units; ledger.base = BASE; ledger.granules = GRANULES; bits = 0; memset(bos, 0, sizeof(bos));
      srand(1234 + pct);
      for (unsigned long it = 0; it < iters; it++) {
         if (rand() % 100 < 52) {
            static const uint64_t sizes[] = {0x4000, 0x10000, 0xb0000, 0x100000, 0x1f0000, 0x200000, 0x204000, 0x300000, 0x400000, 0x690000, 0x780000, 0x1000000};
            uint64_t bytes = sizes[rand() % (sizeof(sizes) / sizeof(sizes[0]))];
            if (rand() % 3 == 0) bytes += (uint64_t)(rand() % 8) * RADV_PS5_PAGE_BYTES;
            alloc_bo(bytes, (rand() % 5 == 0) ? 2 : 1, rand() % 50 == 0);
            check("alloc");
         } else {
            int live[64], n = 0;
            for (int i = 0; i < 64; i++) if (bos[i].live) live[n++] = i;
            if (n) { free_bo(live[rand() % n]); check("free"); }
         }
      }
      printf("fail_pct=%u: violations=%lu failed_fixed_maps=%lu placed_elsewhere=%lu unbacked_holes=%lu\n", pct, violations, failed_fixed, elsewhere, holes);
   }
   return violations ? 1 : 0;
}
