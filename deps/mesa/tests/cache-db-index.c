/* Host test of the shader cache database's index in memory (src/util/mesa_cache_db.c, patch 0202): one flat array of 32-byte slots instead of a
 * ralloc'd entry per cache entry in a pointer hash table (about 128 bytes per entry, 68 MiB for the GPU server's 546,000 entries).
 *   1. an owned database of 200,000 entries holds at most 56 bytes of heap per entry, every entry reads back, a key never written misses;
 *   2. removals (a compaction each) take exactly their entries, the rest stays readable (entries move in the array when one goes);
 *   3. a write of a key already there is a success and adds nothing;
 *   4. reopened shared (not owned), the index loaded from the file holds at most 56 bytes per entry and finds the same entries.
 * Run by cache-db-index.sh, which builds the real mesa_cache_db.c. */
#define _GNU_SOURCE
#include <malloc.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include "util/mesa_cache_db.h"

/* os_time.c needs Mesa's c11 layer; the database only reads the clock. */
int64_t
os_time_get_nano(void)
{
   struct timespec ts;
   clock_gettime(CLOCK_MONOTONIC, &ts);
   return (int64_t)ts.tv_sec * 1000000000 + ts.tv_nsec;
}

/* ralloc and os_misc reach these; the test needs neither their real versions nor the libraries behind them. */
size_t
u_printf_length(const char *fmt, va_list args)
{
   return vsnprintf(NULL, 0, fmt, args);
}

char *
os_read_file(const char *filename, size_t *size)
{
   (void)filename;
   (void)size;
   return NULL;
}

#define CHECK(cond) do { if (!(cond)) { fprintf(stderr, "FAIL %s:%d %s\n", __FILE__, __LINE__, #cond); exit(1); } } while (0)
#define N 200000u
#define PER_ENTRY_MAX 56

static void
key_of(uint8_t key[32], unsigned i)
{
   uint64_t x = (uint64_t)i + 1;  /* splitmix64: the first 8 bytes are the index's hash */
   x = (x ^ (x >> 30)) * 0xbf58476d1ce4e5b9ull;
   x = (x ^ (x >> 27)) * 0x94d049bb133111ebull;
   x ^= x >> 31;
   memcpy(key, &x, 8);
   memset(key + 8, 0, 24);
   memcpy(key + 8, &i, sizeof(i));
}

static size_t
heap_bytes(void)
{
   const struct mallinfo2 m = mallinfo2();
   return m.uordblks + m.hblkhd;
}

static int
reads_back(struct mesa_cache_db *db, unsigned i)
{
   uint8_t key[32];
   size_t size = 0;
   key_of(key, i);
   unsigned *const data = mesa_cache_db_read_entry(db, key, &size);
   const int ok = data && size == sizeof(i) && *data == i;
   free(data);
   return ok;
}

static int
removed(unsigned i)
{
   return i % 20011 == 7;
}

int
main(void)
{
   char dir[] = "/tmp/cache-db-index-XXXXXX";
   CHECK(mkdtemp(dir));
   struct mesa_cache_db db;
   uint8_t key[32];

   /* 1. owned, written entry by entry */
   memset(&db, 0, sizeof(db));
   const size_t before = heap_bytes();
   CHECK(mesa_cache_db_open_exclusive(&db, dir));
   mesa_cache_db_set_size_limit(&db, 1ull << 30);
   for (unsigned i = 0; i < N; i++) {
      key_of(key, i);
      CHECK(mesa_cache_db_entry_write(&db, key, &i, sizeof(i)));
   }
   const size_t written = heap_bytes();
   printf("owned: %u entries, %.1f bytes of heap per entry\n", N, (double)(written - before) / N);
   CHECK(written - before <= (size_t)N * PER_ENTRY_MAX);
   for (unsigned i = 0; i < N; i++)
      CHECK(reads_back(&db, i));
   key_of(key, N + 5);
   size_t size;
   CHECK(!mesa_cache_db_read_entry(&db, key, &size));

   /* 2. removals */
   unsigned gone = 0;
   for (unsigned i = 0; i < N; i++) {
      if (!removed(i))
         continue;
      key_of(key, i);
      CHECK(mesa_cache_db_entry_remove(&db, key));
      gone++;
   }
   for (unsigned i = 0; i < N; i++)
      CHECK(reads_back(&db, i) == !removed(i));
   printf("removed %u entries; the other %u read back\n", gone, N - gone);

   /* 3. a key already there */
   unsigned again = 3;
   key_of(key, again);
   CHECK(mesa_cache_db_entry_write(&db, key, &again, sizeof(again)));
   CHECK(reads_back(&db, again));
   mesa_cache_db_close(&db);

   /* 4. shared, loaded from the files */
   memset(&db, 0, sizeof(db));
   const size_t before_load = heap_bytes();
   CHECK(mesa_cache_db_open(&db, dir));
   mesa_cache_db_set_size_limit(&db, 1ull << 30);
   const size_t loaded = heap_bytes();
   printf("shared: %u entries loaded, %.1f bytes of heap per entry\n", N - gone, (double)(loaded - before_load) / (N - gone));
   CHECK(loaded - before_load <= (size_t)(N - gone) * PER_ENTRY_MAX);
   for (unsigned i = 0; i < N; i += 7)
      CHECK(reads_back(&db, i) == !removed(i));
   mesa_cache_db_close(&db);

   CHECK(mesa_db_wipe_path(dir));
   rmdir(dir);
   printf("cache-db-index: passed\n");
   return 0;
}
