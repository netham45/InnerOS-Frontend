/* Host test of patch 0133: an owned cache database's writes and compactions run beside the lookups.
 *
 * The database is filled to its size limit on real files; the next write forces the compaction (a copy of the newer half of the entries, paced so that it lasts a
 * while).  Meanwhile reader threads look up the entries that survive, and other threads write new entries.  What must hold:
 *  1. no lookup waits for the compaction: the slowest lookup of the readers is far shorter than the compaction (before the patch the database lock was held across
 *     the whole copy, and a lookup took as long as the compaction);
 *  2. a lookup of an entry that survives never misses and never returns another entry's bytes, during the copy and after the swap;
 *  3. the writers that waited for the compaction succeed, and their entries read back at once;
 *  4. after the swap the evicted entries miss, the others hit, the descriptors of the old files are closed (the process holds the same number of descriptors as before),
 *     the files hold exactly the survivors and the new entries, and a reopened database serves them;
 *  5. a removal (the other compaction) drops its entry and keeps the rest;
 *  6. the access times of entries a compaction evicts (hit but not yet written to the index file) are not used after the swap freed them (AddressSanitizer);
 *  7. a reader that took the old files before the swap is waited for: its descriptors stay open until it has read (the readers sleep 300 us in pread).
 *
 * Compiled with the real mesa_cache_db.c; clocks and the two calls pass through (-Dclock_gettime, -Dpread, -Dfread as in cache-db-reads.sh).
 *   CAP_MIB (default 96), BLOB_KIB (48), RATE_MBPS (160: the compaction's pace). */
#define _GNU_SOURCE
#include <dirent.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#include "util/mesa_cache_db.h"

int64_t
os_time_get_nano(void)
{
   struct timespec ts;
   clock_gettime(CLOCK_MONOTONIC, &ts);
   return (int64_t)ts.tv_sec * 1000000000ll + ts.tv_nsec;
}

int64_t
os_time_get(void)
{
   return os_time_get_nano() / 1000;
}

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

int
test_clock_gettime(clockid_t clock, struct timespec *ts)
{
   return clock_gettime(clock, ts);
}

/* the reader threads wait here between taking a file descriptor and reading with it: the window a compaction's swap must not close the old files in */
static __thread int slow_pread;

ssize_t
test_pread(int fd, void *buf, size_t n, off_t off)
{
   if (slow_pread)
      usleep(slow_pread);
   return pread(fd, buf, n, off);
}

size_t
test_fread(void *buf, size_t size, size_t n, FILE *f)
{
   return fread(buf, size, n, f);
}

#define CHECK(cond) do { if (!(cond)) { fprintf(stderr, "FAIL %s:%d %s\n", __FILE__, __LINE__, #cond); exit(1); } } while (0)

static unsigned blob_bytes;

static void
key_of(uint8_t key[32], unsigned i)
{
   memset(key, 0, 32);
   memcpy(key, &i, sizeof(i));
   key[8] = 0x5a;
   key[5] = 0xa5; /* an index entry with hash 0 is invalid: key 0 must not hash to 0 */
   key[12] = (uint8_t)(i * 7);
}

static unsigned
size_of(unsigned i)
{
   return blob_bytes + (i % 5) * 16; /* sizes differ: the runs of neighbours the copy reads are not all alike */
}

static void
fill(char *blob, unsigned i)
{
   for (unsigned b = 0; b < size_of(i); b++)
      blob[b] = (char)(i * 31 + b * 7 + (b >> 8));
}

static int
blob_ok(const char *blob, size_t size, unsigned i)
{
   if (size != size_of(i))
      return 0;
   for (unsigned b = 0; b < size; b++)
      if (blob[b] != (char)(i * 31 + b * 7 + (b >> 8)))
         return 0;
   return 1;
}

static struct mesa_cache_db db;

static bool
put(unsigned i)
{
   uint8_t key[32];
   char *blob = malloc(size_of(i));

   key_of(key, i);
   fill(blob, i);
   bool ok = mesa_cache_db_entry_write(&db, key, blob, size_of(i));
   free(blob);
   return ok;
}

/* 1 hit with the right bytes, 0 miss, -1 wrong bytes */
static int
get(unsigned i)
{
   uint8_t key[32];
   size_t size = 0;

   key_of(key, i);
   void *blob = mesa_cache_db_read_entry(&db, key, &size);
   if (!blob)
      return 0;
   int ok = blob_ok(blob, size, i) ? 1 : -1;
   free(blob);
   return ok;
}

static unsigned
open_fds(void)
{
   DIR *d = opendir("/proc/self/fd");
   unsigned n = 0;
   if (!d)
      return 0;
   while (readdir(d))
      n++;
   closedir(d);
   return n - 1; /* the directory's own descriptor */
}

static uint64_t
now_ns(void)
{
   return (uint64_t)os_time_get_nano();
}

static atomic_int stop;
static atomic_int swapped; /* the compaction is over */

struct reader {
   unsigned lo, hi;       /* entries it looks up */
   int must_hit;          /* a miss is a failure (the entries that survive) */
   unsigned long lookups, misses, wrong, during;
   uint64_t max_ns;
};

static void *
reader_main(void *p)
{
   struct reader *r = p;
   unsigned x = r->lo * 2654435761u + 1;

   slow_pread = 300;

   while (!atomic_load(&stop)) {
      x = x * 1664525u + 1013904223u;
      unsigned i = r->lo + (x >> 8) % (r->hi - r->lo);
      uint64_t t0 = now_ns();
      int v = get(i);
      uint64_t dt = now_ns() - t0;

      r->lookups++;
      if (!atomic_load(&swapped))
         r->during++;
      if (dt > r->max_ns)
         r->max_ns = dt;
      if (v < 0)
         r->wrong++;
      if (v == 0 && r->must_hit)
         r->misses++;
   }
   return NULL;
}

struct writer {
   unsigned first, count;
   unsigned ok, readback;
};

static void *
writer_main(void *p)
{
   struct writer *w = p;

   for (unsigned k = 0; k < w->count; k++) {
      if (put(w->first + k)) {
         w->ok++;
         if (get(w->first + k) == 1)
            w->readback++;
      }
   }
   return NULL;
}

static uint64_t
file_size(const char *dir, const char *name)
{
   char path[512];
   struct stat st;

   snprintf(path, sizeof(path), "%s/%s", dir, name);
   return stat(path, &st) ? 0 : (uint64_t)st.st_size;
}

int
main(void)
{
   const unsigned cap_mib = getenv("CAP_MIB") ? (unsigned)atoi(getenv("CAP_MIB")) : 96;
   blob_bytes = (getenv("BLOB_KIB") ? (unsigned)atoi(getenv("BLOB_KIB")) : 48) * 1024;
   const char *rate = getenv("RATE_MBPS") ? getenv("RATE_MBPS") : "160";
   char dir[] = "/tmp/cache-db-compact-XXXXXX";
   const uint64_t cap = (uint64_t)cap_mib << 20;

   CHECK(mkdtemp(dir));
   setenv("MESA_CACHE_DB_COMPACT_MBPS", rate, 1);

   const unsigned fds0 = open_fds();
   CHECK(mesa_cache_db_open_exclusive(&db, dir));
   mesa_cache_db_set_size_limit(&db, cap);

   /* fill to the limit: one more entry has no room */
   unsigned n = 0, used = 0; /* the entries' bytes: the database has room while used + the next <= the limit */
   while (used + size_of(n) + mesa_cache_db_file_entry_size() <= cap) {
      CHECK(put(n));
      used += size_of(n) + mesa_cache_db_file_entry_size();
      n++;
   }
   CHECK(n > 200);
   CHECK(!mesa_cache_db_has_space(&db, size_of(n)));
   for (unsigned i = 0; i < n; i += 97)
      CHECK(get(i) == 1);
   /* the access times: the first 58 % were read once, long ago; everything after them is newer */
   usleep(20000);
   const unsigned lo_kept = n * 65 / 100;
   for (unsigned i = n * 58 / 100; i < n; i++)
      CHECK(get(i) == 1);

   const unsigned fds1 = open_fds();

   /* readers of the entries that survive, readers of the ones that go, and three writers; the first write starts the compaction */
   enum { READERS = 4, OLD_READERS = 2, WRITERS = 3 };
   struct reader readers[READERS + OLD_READERS];
   pthread_t rt[READERS + OLD_READERS], wt[WRITERS];
   struct writer writers[WRITERS];

   for (unsigned k = 0; k < READERS + OLD_READERS; k++) {
      readers[k] = (struct reader){ .lo = k < READERS ? lo_kept : 0, .hi = k < READERS ? n : n * 5 / 100, .must_hit = k < READERS };
      CHECK(!pthread_create(&rt[k], NULL, reader_main, &readers[k]));
   }
   usleep(50000); /* the readers are going */

   const uint64_t t0 = now_ns();
   for (unsigned k = 0; k < WRITERS; k++) {
      writers[k] = (struct writer){ .first = 100000 + k * 1000, .count = 20 };
      CHECK(!pthread_create(&wt[k], NULL, writer_main, &writers[k]));
   }
   for (unsigned k = 0; k < WRITERS; k++)
      pthread_join(wt[k], NULL);
   const uint64_t compaction_ns = now_ns() - t0;
   atomic_store(&swapped, 1);
   usleep(100000);
   atomic_store(&stop, 1);
   uint64_t max_ns = 0;
   unsigned long lookups = 0, during = 0;
   for (unsigned k = 0; k < READERS + OLD_READERS; k++) {
      pthread_join(rt[k], NULL);
      CHECK(readers[k].wrong == 0);
      CHECK(readers[k].misses == 0);
      if (k < READERS) {
         if (readers[k].max_ns > max_ns)
            max_ns = readers[k].max_ns;
         lookups += readers[k].lookups;
         during += readers[k].during;
      }
   }
   printf("compaction and the writes behind it %.0f ms; %lu lookups of surviving entries (%lu while it ran), slowest %.2f ms\n", compaction_ns / 1e6, lookups, during, max_ns / 1e6);
   CHECK(max_ns < 60u * 1000000u);               /* no lookup waited for it ... */
   CHECK(compaction_ns > 300u * 1000000u);       /* ... though it lasted ... */
   CHECK(during > 100);                          /* ... and the readers kept going meanwhile */

   for (unsigned k = 0; k < WRITERS; k++)
      CHECK(writers[k].ok == writers[k].count && writers[k].readback == writers[k].count);

   /* what survived, what went (the oldest by last access: the entries nobody read after the fill, less the few the first pass touched) */
   unsigned evicted = 0;
   unsigned char *survived = calloc(n, 1);
   for (unsigned i = 0; i < n; i++) {
      int v = get(i);
      CHECK(v >= 0);
      CHECK(i < lo_kept || v == 1);
      survived[i] = (unsigned char)v;
      if (!v)
         evicted++;
   }
   CHECK(evicted > n * 40 / 100 && evicted < n * 60 / 100);
   for (unsigned k = 0; k < WRITERS; k++)
      for (unsigned j = 0; j < writers[k].count; j++)
         CHECK(get(writers[k].first + j) == 1);
   CHECK(mesa_cache_db_has_space(&db, size_of(0)));
   CHECK(open_fds() == fds1);                      /* the old files are closed */
   CHECK(fds1 == fds0 + 4);

   /* the files hold the survivors and the new entries, and nothing else */
   uint64_t want = 20; /* the header */
   for (unsigned i = 0; i < n; i++)
      if (survived[i])
         want += size_of(i) + mesa_cache_db_file_entry_size();
   free(survived);
   for (unsigned k = 0; k < WRITERS; k++)
      for (unsigned j = 0; j < writers[k].count; j++)
         want += size_of(writers[k].first + j) + mesa_cache_db_file_entry_size();
   CHECK(file_size(dir, "mesa_cache.db") == want);
   CHECK(file_size(dir, "mesa_cache.idx") == 20 + (uint64_t)((n - evicted) + WRITERS * 20) * 28);

   /* a removal: its entry goes, the rest stays */
   {
      uint8_t key[32];
      key_of(key, n - 1);
      CHECK(mesa_cache_db_entry_remove(&db, key));
      CHECK(get(n - 1) == 0);
      for (unsigned i = lo_kept; i < n - 1; i++)
         CHECK(get(i) == 1);
      for (unsigned j = 0; j < writers[0].count; j++)
         CHECK(get(writers[0].first + j) == 1);
      CHECK(open_fds() == fds1);
   }

   /* a reopened database serves them */
   mesa_cache_db_close(&db);
   memset(&db, 0, sizeof(db));
   CHECK(open_fds() == fds0);
   CHECK(mesa_cache_db_open_exclusive(&db, dir));
   mesa_cache_db_set_size_limit(&db, cap);
   for (unsigned i = lo_kept; i < n - 1; i++)
      CHECK(get(i) == 1);
   CHECK(get(n - 1) == 0);
   for (unsigned k = 0; k < WRITERS; k++)
      for (unsigned j = 0; j < writers[k].count; j++)
         CHECK(get(writers[k].first + j) == 1);
   CHECK(put(424242) && get(424242) == 1);
   mesa_cache_db_close(&db);

   char cmd[600];

   /* 6: 240 entries all hit (fewer than the 256 that make a batch of access times), the oldest hit ones evicted by the next write's compaction; then a few new entries
    * hit: a list that still names the evicted ones (freed by the swap) is read at the next batch */
   {
      char dir2[] = "/tmp/cache-db-compact2-XXXXXX";
      const unsigned n2 = 240;
      uint64_t cap2 = 0;

      CHECK(mkdtemp(dir2));
      for (unsigned i = 0; i < n2; i++)
         cap2 += size_of(i) + mesa_cache_db_file_entry_size();
      memset(&db, 0, sizeof(db));
      CHECK(mesa_cache_db_open_exclusive(&db, dir2));
      mesa_cache_db_set_size_limit(&db, cap2 + 64);
      for (unsigned i = 0; i < n2; i++)
         CHECK(put(i));
      CHECK(!mesa_cache_db_has_space(&db, size_of(n2)));
      for (unsigned i = 0; i < n2; i++) {
         CHECK(get(i) == 1);
         usleep(50);
      }
      CHECK(put(700000));                  /* no room: the compaction evicts the oldest accessed */
      unsigned gone = 0;
      for (unsigned i = 0; i < 20; i++)
         gone += get(i) == 0;
      CHECK(gone > 0);                      /* the first ones, hit first, went */
      for (unsigned k = 1; k <= 30; k++)
         CHECK(put(700000 + k) && get(700000 + k) == 1);
      mesa_cache_db_close(&db);
      snprintf(cmd, sizeof(cmd), "rm -rf '%s'", dir2);
      CHECK(!system(cmd));
   }

   snprintf(cmd, sizeof(cmd), "rm -rf '%s'", dir);
   CHECK(!system(cmd));
   puts("cache-db-compact: lookups run beside a compaction and the writes behind it; the swap leaves the survivors, the new entries and no old descriptor");
   return 0;
}
