/* Host test of patch 0124: the cache DB's access times are comparable across boots, so a full cache evicts the entries of dead builds, not the newest.
 * Two sessions of one database, each on its own boot: the first (an old build) wrote entries at a large monotonic uptime, the second (the current build) writes
 * after a reboot at a small one. The clocks are faked: CLOCK_REALTIME advances across the boots, os_time_get_nano() (CLOCK_MONOTONIC) restarts. */
#define _GNU_SOURCE
#include <assert.h>
#include <stdarg.h>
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

int
test_clock_gettime(clockid_t clock, struct timespec *ts)
{
   uint64_t ns = clock == CLOCK_REALTIME ? fake_real_ns : fake_mono_ns;
   ts->tv_sec = ns / 1000000000ull;
   ts->tv_nsec = ns % 1000000000ull;
   return 0;
}

#define CHECK(cond) do { if (!(cond)) { fprintf(stderr, "FAIL %s:%d %s\n", __FILE__, __LINE__, #cond); exit(1); } } while (0)
#define BLOB 1024
#define LIMIT (64 * 1024)
#define PER_BOOT 40

static void
key_of(uint8_t key[32], unsigned boot, unsigned i)
{
   memset(key, 0, 32);
   key[0] = boot;
   key[1] = i;
   key[8] = 0x5a;
}

static void
session(const char *dir, unsigned boot, uint64_t real_s, uint64_t mono_s)
{
   struct mesa_cache_db db = {0};
   uint8_t key[32];
   char blob[BLOB];

   fake_real_ns = real_s * 1000000000ull;
   fake_mono_ns = mono_s * 1000000000ull;
   CHECK(mesa_cache_db_open_exclusive(&db, dir));
   mesa_cache_db_set_size_limit(&db, LIMIT);
   for (unsigned i = 0; i < PER_BOOT; i++) {
      key_of(key, boot, i);
      memset(blob, boot * 16 + i, sizeof(blob));
      CHECK(mesa_cache_db_entry_write(&db, key, blob, sizeof(blob)));
      fake_real_ns += 1000000000ull;
      fake_mono_ns += 1000000000ull;
   }
   mesa_cache_db_close(&db);
}

int
main(void)
{
   char dir[] = "/tmp/cache-db-time-XXXXXX";
   CHECK(mkdtemp(dir));

   /* Boot 1: an old build, after a day of uptime. Boot 2: the current build, a day later in real time, a minute after the boot. */
   session(dir, 1, 1700000000, 86400);
   session(dir, 2, 1700086400, 60);

   struct mesa_cache_db db = {0};
   uint8_t key[32];
   unsigned old_left = 0, new_left = 0;

   CHECK(mesa_cache_db_open_exclusive(&db, dir));
   mesa_cache_db_set_size_limit(&db, LIMIT);
   for (unsigned i = 0; i < PER_BOOT; i++) {
      size_t size;
      void *data;

      key_of(key, 1, i);
      if ((data = mesa_cache_db_read_entry(&db, key, &size)))
         old_left++, free(data);
      key_of(key, 2, i);
      if ((data = mesa_cache_db_read_entry(&db, key, &size)))
         new_left++, free(data);
   }
   mesa_cache_db_close(&db);

   char cmd[128];
   snprintf(cmd, sizeof(cmd), "rm -rf %s", dir);
   CHECK(!system(cmd));

   printf("old build entries left %u of %u, current build %u of %u\n", old_left, PER_BOOT, new_left, PER_BOOT);
   /* The cache filled (compaction ran: old entries were evicted) and everything the current build wrote is still there. */
   CHECK(old_left < PER_BOOT);
   CHECK(new_left == PER_BOOT);
   printf("ok\n");
   return 0;
}
