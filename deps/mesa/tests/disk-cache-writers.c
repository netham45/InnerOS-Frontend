/* Host test of patch 0203: every disk cache of a process writes through one pool of four writer threads ("disk$"), not four threads of its own.
 *   1. eight caches open at once run at most four writer threads in all (before 0203 each cache started its own, up to 32);
 *   2. each cache's entries are written and read back after disk_cache_wait_for_idle;
 *   3. caches destroyed with writes still in their backlogs write them first and leave the pool to the others.
 * Build against the util library of a Linux build of the patched tree (BUILD), e.g. on kvmhost:
 *   gcc -std=gnu11 -O1 -g -Wall -Werror -DENABLE_SHADER_CACHE -I MESA/src -I MESA/src/util -I MESA/include -I BUILD/src -I BUILD/src/util \
 *       deps/mesa/tests/disk-cache-writers.c BUILD/src/util/libmesa_util.a BUILD/src/util/blake3/libblake3.a -lz -lm -ldl -lpthread \
 *       -o disk-cache-writers && ./disk-cache-writers */
#define _GNU_SOURCE
#include <dirent.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "util/disk_cache.h"

#define CHECK(cond) do { if (!(cond)) { fprintf(stderr, "FAIL %s:%d %s\n", __FILE__, __LINE__, #cond); exit(1); } } while (0)
#define CACHES 8
#define ENTRIES 64

/* The process's threads but this one: nothing else of the test starts any, so they are the caches' writers. */
static unsigned
writer_threads(void)
{
   unsigned n = 0;
   DIR *const tasks = opendir("/proc/self/task");
   struct dirent *t;
   while (tasks && (t = readdir(tasks))) {
      if (t->d_name[0] != '.' && (pid_t)atoi(t->d_name) != gettid())
         n++;
   }
   if (tasks)
      closedir(tasks);
   return n;
}

static void
key_of(struct disk_cache *cache, unsigned c, unsigned i, cache_key key)
{
   char name[32];
   snprintf(name, sizeof(name), "cache %u entry %u", c, i);
   disk_cache_compute_key(cache, name, strlen(name), key);
}

int
main(void)
{
   char dir[] = "/tmp/disk-cache-writers-XXXXXX";
   CHECK(mkdtemp(dir));
   setenv("MESA_SHADER_CACHE_DIR", dir, 1);
   setenv("MESA_SHADER_CACHE_DISABLE", "false", 1);

   struct disk_cache *caches[CACHES];
   char id[32], payload[4096];
   cache_key key;

   for (unsigned c = 0; c < CACHES; c++) {
      snprintf(id, sizeof(id), "writers-%u", c);
      caches[c] = disk_cache_create("radv-test", id, 0);
      CHECK(caches[c]);
   }
   for (unsigned c = 0; c < CACHES; c++) {
      for (unsigned i = 0; i < ENTRIES; i++) {
         memset(payload, (int)(c * ENTRIES + i), sizeof(payload));
         key_of(caches[c], c, i, key);
         disk_cache_put(caches[c], key, payload, sizeof(payload), NULL);
      }
   }
   const unsigned threads = writer_threads();
   printf("%u caches open: %u writer threads\n", CACHES, threads);
   CHECK(threads >= 1 && threads <= 4); /* the pool starts threads as work comes, up to four */

   for (unsigned c = 0; c < CACHES; c++) {
      disk_cache_wait_for_idle(caches[c]);
      for (unsigned i = 0; i < ENTRIES; i++) {
         size_t size = 0;
         key_of(caches[c], c, i, key);
         void *const got = disk_cache_get(caches[c], key, &size);
         CHECK(got && size == sizeof(payload));
         memset(payload, (int)(c * ENTRIES + i), sizeof(payload));
         CHECK(!memcmp(got, payload, size));
         free(got);
      }
   }
   printf("%u entries written and read back\n", CACHES * ENTRIES);

   /* destroyed with full backlogs: each waits for its own writes */
   for (unsigned c = 0; c < CACHES; c++) {
      for (unsigned i = ENTRIES; i < 2 * ENTRIES; i++) {
         key_of(caches[c], c, i, key);
         disk_cache_put(caches[c], key, payload, sizeof(payload), NULL);
      }
      if (c % 2)
         disk_cache_destroy(caches[c]);
   }
   for (unsigned c = 0; c < CACHES; c += 2) {
      disk_cache_wait_for_idle(caches[c]);
      key_of(caches[c], c, 2 * ENTRIES - 1, key);
      size_t size = 0;
      void *const got = disk_cache_get(caches[c], key, &size);
      CHECK(got && size == sizeof(payload));
      free(got);
      disk_cache_destroy(caches[c]);
   }
   CHECK(writer_threads() <= 4);

   char command[96];
   snprintf(command, sizeof(command), "rm -rf %s", dir);
   CHECK(system(command) == 0);
   printf("disk-cache-writers: passed\n");
   return 0;
}
