/* Host test of patch 0114 (process-wide disk-cache write backlog cap).  disk-cache-backlog.sh cuts the real cache_release_put_bytes /
 * cache_reserve_put_bytes out of the patched src/util/disk_cache.c into backlog.inc and builds this file around it, so the code under test is the
 * patched Mesa code, not a copy. */
#include <assert.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef pthread_mutex_t mtx_t;
#define mtx_lock pthread_mutex_lock
#define mtx_unlock pthread_mutex_unlock
#define PROFILE_INC(x) ((void)0)

struct disk_cache {
   mtx_t backlog_lock;
   size_t backlog_bytes;
   unsigned write_drops;
};

#include "backlog.inc"

#define MIB ((size_t)1 << 20)

static void cache_init(struct disk_cache *c)
{
   memset(c, 0, sizeof(*c));
   pthread_mutex_init(&c->backlog_lock, NULL);
}

static void test_single_cache(void)
{
   struct disk_cache c;
   cache_init(&c);
   size_t held = 0;
   while (cache_reserve_put_bytes(&c, MIB))
      held += MIB;
   assert(held == DISK_CACHE_QUEUED_BYTES_MAX);                 /* the per-cache bound is unchanged */
   assert(disk_cache_process_backlog_bytes == held && c.write_drops == 1);
   for (size_t i = 0; i < held / MIB; i++)
      cache_release_put_bytes(&c, MIB);
   assert(disk_cache_process_backlog_bytes == 0 && c.backlog_bytes == 0);
   puts("PASS per-cache bound unchanged, counter returns to zero");
}

static void test_fifteen_instances(void)
{
   /* 15 Venus contexts x 2 caches each, a slow disk: nothing drains. */
   struct disk_cache c[30];
   for (int i = 0; i < 30; i++)
      cache_init(&c[i]);
   size_t held = 0;
   unsigned drops = 0;
   for (int round = 0; round < 64; round++)
      for (int i = 0; i < 30; i++) {
         if (cache_reserve_put_bytes(&c[i], MIB))
            held += MIB;
      }
   for (int i = 0; i < 30; i++)
      drops += c[i].write_drops;
   printf("  30 caches, nothing drained: %zu MiB queued (30 x 16 MiB = 480 MiB without the process cap), %u writes dropped\n", held / MIB, drops);
   assert(held == DISK_CACHE_PROCESS_QUEUED_BYTES_MAX);
   assert(disk_cache_process_backlog_bytes == held);
   for (int i = 0; i < 30; i++)
      assert(c[i].backlog_bytes <= DISK_CACHE_QUEUED_BYTES_MAX);
   /* draining one cache makes room for any other */
   const size_t freed = c[3].backlog_bytes;
   assert(freed > 0);
   for (size_t i = 0; i < freed / MIB; i++)
      cache_release_put_bytes(&c[3], MIB);
   assert(cache_reserve_put_bytes(&c[17], MIB));
   puts("PASS 30 caches share one process-wide bound; draining frees room for the others");
   for (int i = 0; i < 30; i++) {
      const size_t left = c[i].backlog_bytes;
      for (size_t k = 0; k < left / MIB; k++)
         cache_release_put_bytes(&c[i], MIB);
   }
   assert(disk_cache_process_backlog_bytes == 0);
}

static struct disk_cache stress_caches[8];
static atomic_size_t max_seen;
static atomic_int errors;

static void *stress(void *arg)
{
   unsigned seed = (unsigned)(uintptr_t)arg * 7919u + 1;
   struct disk_cache *c = &stress_caches[(uintptr_t)arg % 8];
   size_t mine[64];
   unsigned n = 0;
   for (int i = 0; i < 200000; i++) {
      if (n < 64 && (rand_r(&seed) & 1)) {
         const size_t sz = (size_t)(rand_r(&seed) % (3 * MIB)) + 1;
         if (cache_reserve_put_bytes(c, sz))
            mine[n++] = sz;
      } else if (n) {
         cache_release_put_bytes(c, mine[--n]);
      }
      const size_t seen = __atomic_load_n(&disk_cache_process_backlog_bytes, __ATOMIC_RELAXED);
      size_t m = atomic_load(&max_seen);
      while (seen > m && !atomic_compare_exchange_weak(&max_seen, &m, seen));
      if (seen > DISK_CACHE_PROCESS_QUEUED_BYTES_MAX)   /* the counter itself never exceeds the cap (compare-exchange, no add-then-undo) */
         atomic_fetch_add(&errors, 1);
   }
   while (n)
      cache_release_put_bytes(c, mine[--n]);
   return NULL;
}

static void test_stress(void)
{
   for (int i = 0; i < 8; i++)
      cache_init(&stress_caches[i]);
   pthread_t th[16];
   for (uintptr_t i = 0; i < 16; i++)
      pthread_create(&th[i], NULL, stress, (void *)i);
   for (int i = 0; i < 16; i++)
      pthread_join(th[i], NULL);
   assert(atomic_load(&errors) == 0);
   assert(disk_cache_process_backlog_bytes == 0);
   for (int i = 0; i < 8; i++)
      assert(stress_caches[i].backlog_bytes == 0);
   printf("  stress: 16 producers over 8 caches, peak process backlog %zu MiB (cap %u MiB)\n", atomic_load(&max_seen) / MIB,
          DISK_CACHE_PROCESS_QUEUED_BYTES_MAX >> 20);
   puts("PASS concurrent reserve/release: the counter never leaks and the cap holds");
}

int main(void)
{
   test_single_cache();
   test_fifteen_instances();
   test_stress();
   puts("DISK_CACHE_BACKLOG PASS");
   return 0;
}
