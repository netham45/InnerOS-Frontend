/* Host test of patch 0129: an owned cache database's hits read the data file without the database lock.
 *
 *  1. A reader stuck in the file system does not hold the others up: one thread's read is made to take 300 ms (its fread of the old code, its pread of the new), and a
 *     lookup on another thread must finish in well under that. Before the patch the lock was held across the fread: the whole process waited for it.
 *  2. Readers racing a writer that forces compactions only ever get the entry they asked for (the blob carries its key), or a miss, and the database is not zapped.
 *  3. A hit writes nothing (0217); the access times of the hits reach the index file with the next write (256 or more of them) or at the close, and the entries that were
 *     not read keep the old time.
 *
 * Compiled with the real mesa_cache_db.c; clocks and the two calls are faked: -Dclock_gettime, -Dpread, -Dfread (cache-db-reads.sh). */
#define _GNU_SOURCE
#include <pthread.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include "util/mesa_cache_db.h"

uint64_t fake_mono_ns, fake_real_ns;

int64_t
os_time_get_nano(void)
{
   return (int64_t)fake_mono_ns;
}

int64_t
os_time_get(void)
{
   return (int64_t)(fake_mono_ns / 1000);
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
   uint64_t ns = clock == CLOCK_REALTIME ? fake_real_ns : fake_mono_ns;
   ts->tv_sec = ns / 1000000000ull;
   ts->tv_nsec = ns % 1000000000ull;
   return 0;
}

/* The slow file system: the calling thread's next pread or fread takes 300 ms. */
static __thread int slow_next;
static volatile int slow_calls;

static void
maybe_slow(void)
{
   if (slow_next) {
      slow_next = 0;
      __sync_fetch_and_add(&slow_calls, 1);
      usleep(300000);
   }
}

ssize_t
test_pread(int fd, void *buf, size_t n, off_t off)
{
   maybe_slow();
   return pread(fd, buf, n, off);
}

size_t
test_fread(void *buf, size_t size, size_t n, FILE *f)
{
   maybe_slow();
   return fread(buf, size, n, f);
}

#define CHECK(cond) do { if (!(cond)) { fprintf(stderr, "FAIL %s:%d %s\n", __FILE__, __LINE__, #cond); exit(1); } } while (0)
#define BLOB 1024

static void
key_of(uint8_t key[32], unsigned i)
{
   memset(key, 0, 32);
   memcpy(key, &i, sizeof(i));
   key[8] = 0x5a;
   key[5] = 0xa5; /* the hash is the first 8 bytes: an index entry with hash 0 is invalid, key 0 included */
}

static void
fill(char *blob, unsigned i)
{
   for (unsigned b = 0; b < BLOB; b++)
      blob[b] = (char)(i * 31 + b);
}

static int
blob_ok(const char *blob, size_t size, unsigned i)
{
   char want[BLOB];

   fill(want, i);
   return size == BLOB && !memcmp(blob, want, BLOB);
}

static struct mesa_cache_db db;

struct slow_arg {
   unsigned key;
   int ok;
};

static void *
slow_reader(void *arg)
{
   struct slow_arg *a = arg;
   uint8_t key[32];
   size_t size;
   void *data;

   key_of(key, a->key);
   slow_next = 1;
   data = mesa_cache_db_read_entry(&db, key, &size);
   a->ok = data && blob_ok(data, size, a->key);
   free(data);
   return NULL;
}

static double
now_s(void)
{
   struct timespec ts;

   clock_gettime(CLOCK_MONOTONIC, &ts);
   return ts.tv_sec + ts.tv_nsec / 1e9;
}

/* ---- 2 ---- */
static volatile int stop;
static volatile unsigned writer_next;
static volatile int bad;
static volatile unsigned long hits, misses;
#define LOAD(v) __atomic_load_n(&(v), __ATOMIC_ACQUIRE)
#define STORE(v, x) __atomic_store_n(&(v), (x), __ATOMIC_RELEASE)

static void *
reader(void *arg)
{
   unsigned seed = (unsigned)(uintptr_t)arg;
   uint8_t key[32];

   while (!LOAD(stop)) {
      /* the base entries, and the newest ones the writer has made */
      unsigned i = rand_r(&seed) % (LOAD(writer_next) ? LOAD(writer_next) : 1);
      size_t size;
      void *data;

      key_of(key, i);
      data = mesa_cache_db_read_entry(&db, key, &size);
      if (data) {
         if (!blob_ok(data, size, i))
            STORE(bad, 1);
         __sync_fetch_and_add(&hits, 1);
      } else {
         __sync_fetch_and_add(&misses, 1);
      }
      free(data);
   }
   return NULL;
}

static void *
writer(void *arg)
{
   char blob[BLOB];
   uint8_t key[32];

   (void)arg;
   while (!LOAD(stop)) {
      unsigned i = LOAD(writer_next);

      key_of(key, i);
      fill(blob, i);
      CHECK(mesa_cache_db_entry_write(&db, key, blob, BLOB));
      STORE(writer_next, i + 1);
      usleep(200);
   }
   return NULL;
}

/* The index file's access times: hash -> time. */
static unsigned
index_times_since(const char *dir, uint64_t since_ns, unsigned *total)
{
   char path[256];
   unsigned newer = 0;
   unsigned char entry[28];

   snprintf(path, sizeof(path), "%s/mesa_cache.idx", dir);
   FILE *f = fopen(path, "rb");
   CHECK(f);
   CHECK(!fseek(f, 20, SEEK_SET));
   *total = 0;
   while (fread(entry, 1, sizeof(entry), f) == sizeof(entry)) {
      uint64_t time;

      memcpy(&time, entry + 12, sizeof(time));
      (*total)++;
      if (time >= since_ns)
         newer++;
   }
   fclose(f);
   return newer;
}

static void
remove_dir(const char *dir)
{
   char cmd[128];

   snprintf(cmd, sizeof(cmd), "rm -rf %s", dir);
   CHECK(!system(cmd));
}

int
main(void)
{
   char dir[] = "/tmp/cache-db-reads-XXXXXX", dir2[] = "/tmp/cache-db-reads2-XXXXXX";
   uint8_t key[32];
   char blob[BLOB];
   size_t size;
   void *data;

   CHECK(mkdtemp(dir) && mkdtemp(dir2));
   const uint64_t day1_ns = 1700000000ull * 1000000000ull, day2_ns = 1700086400ull * 1000000000ull;
   fake_real_ns = day1_ns;
   fake_mono_ns = 100ull * 1000000000ull;

   CHECK(mesa_cache_db_open_exclusive(&db, dir));
   mesa_cache_db_set_size_limit(&db, 1u << 30);
   for (unsigned i = 0; i < 600; i++) {
      key_of(key, i);
      fill(blob, i);
      CHECK(mesa_cache_db_entry_write(&db, key, blob, BLOB));
      fake_real_ns += 1000000;
   }

   /* 1: a read stuck in the file system does not hold up another thread's. */
   pthread_t t;
   struct slow_arg slow = {7, 0};

   CHECK(!pthread_create(&t, NULL, slow_reader, &slow));
   usleep(60000);
   key_of(key, 8);
   double start = now_s();
   data = mesa_cache_db_read_entry(&db, key, &size);
   double took = now_s() - start;
   CHECK(data && blob_ok(data, size, 8));
   free(data);
   pthread_join(t, NULL);
   printf("a lookup while another thread's read took 300 ms: %.1f ms (the read slowed %d time)\n", took * 1000, slow_calls);
   CHECK(slow.ok);
   CHECK(slow_calls == 1);
   CHECK(took < 0.1);

   /* 3: 300 hits of distinct entries, a day later; the index file has them after the close, and only them. */
   fake_real_ns = day2_ns;
   for (unsigned i = 0; i < 300; i++) {
      key_of(key, 100 + i);
      data = mesa_cache_db_read_entry(&db, key, &size);
      CHECK(data && blob_ok(data, size, 100 + i));
      free(data);
   }
   /* A hit writes nothing: its thread is creating a pipeline.  The next write of an entry brings the times along. */
   unsigned total, newer = index_times_since(dir, day2_ns, &total);
   CHECK(total == 600);
   CHECK(newer == 0);
   key_of(key, 600);
   fill(blob, 600);
   CHECK(mesa_cache_db_entry_write(&db, key, blob, BLOB));
   newer = index_times_since(dir, day2_ns, &total);
   CHECK(total == 601);
   CHECK(newer == 301);
   for (unsigned i = 0; i < 10; i++) {
      key_of(key, i);
      data = mesa_cache_db_read_entry(&db, key, &size);
      CHECK(data && blob_ok(data, size, i));
      free(data);
   }
   mesa_cache_db_close(&db);
   newer = index_times_since(dir, day2_ns, &total);
   printf("index file after the close: %u entries, %u with the day-2 time (310 were hit, 1 written)\n", total, newer);
   CHECK(total == 601);
   CHECK(newer == 311);
   remove_dir(dir);

   /* 2: readers racing a writer whose puts force compactions (the limit holds about 900 entries). */
   memset(&db, 0, sizeof(db));
   CHECK(mesa_cache_db_open_exclusive(&db, dir2));
   mesa_cache_db_set_size_limit(&db, 900 * (BLOB + 100));
   for (unsigned i = 0; i < 600; i++) {
      key_of(key, i);
      fill(blob, i);
      CHECK(mesa_cache_db_entry_write(&db, key, blob, BLOB));
   }
   STORE(writer_next, 600);
   pthread_t readers[6], w;
   for (unsigned i = 0; i < 6; i++)
      CHECK(!pthread_create(&readers[i], NULL, reader, (void *)(uintptr_t)(i + 1)));
   CHECK(!pthread_create(&w, NULL, writer, NULL));
   usleep(2500000);
   STORE(stop, 1);
   pthread_join(w, NULL);
   for (unsigned i = 0; i < 6; i++)
      pthread_join(readers[i], NULL);
   printf("readers racing a writer with compactions: %lu hits, %lu misses, %u entries written, alive=%d\n", hits, misses, LOAD(writer_next) - 600,
          (int)db.alive);
   CHECK(!LOAD(bad));
   CHECK(db.alive);
   CHECK(hits > 1000);
   CHECK(LOAD(writer_next) - 600 > 400); /* enough writes to have compacted */
   mesa_cache_db_close(&db);
   remove_dir(dir2);
   printf("ok\n");
   return 0;
}
