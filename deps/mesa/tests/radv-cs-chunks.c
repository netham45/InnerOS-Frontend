/* Host test of the command-stream chunks of the RADV PS5 winsys (radv_ps5_cs.c), run for real.
 *
 * radv-cs-chunks.py cuts the chunk code out of radv_ps5_cs.c (CS_CUT: from RADV_PS5_CS_INITIAL_DW up to radv_ps5_cs_execute_ib) and the
 * stream's structures out of radv_ps5_winsys.h (STRUCT_CUT), and compiles them into this file with Mesa's mutex and dynamic array replaced
 * by small equivalents. Every allocation the cut code makes goes through counted malloc/calloc/free. Checks:
 *   1. a new stream holds 8 KiB, not 80;
 *   2. a split opens a chunk of the size it closes, however few words that one holds (no doubling per split);
 *   3. a stream that grew starts its next recording small again; its words survive every chunk change in order;
 *   4. a small stream never takes a big spare buffer;
 *   5. a device keeps at most 16 MiB of spare buffers, whatever its streams held; what a new stream needs comes from them;
 *   6. a secondary's words and splits land in its parent;
 *   7. four threads recording at once on one device; radv_ps5_cs_spare_free leaves nothing allocated. */
#define _GNU_SOURCE
#include <assert.h>
#include <pthread.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define MIN2(a, b) ((a) < (b) ? (a) : (b))
#define MAX2(a, b) ((a) > (b) ? (a) : (b))

typedef int VkResult;
enum { VK_SUCCESS = 0, VK_ERROR_OUT_OF_HOST_MEMORY = -1 };
enum amd_ip_type { AMD_IP_GFX = 0, AMD_NUM_IP_TYPES };
enum radeon_bo_domain { RADEON_DOMAIN_GTT = 2 };
#define PKT3_NOP 0x10
#define PKT3(op, count, predicate) ((3u << 30) | (((count) & 0x3fff) << 16) | (((op) & 0xff) << 8) | (predicate))
#define PKT3_NOP_PAD PKT3(PKT3_NOP, 0x3fff, 0)
#define RADV_PS5_SUSPEND_PART_DW (64u * 1024)

struct radeon_winsys_bo;
struct radeon_winsys {
   int unused;
};
struct ac_cmdbuf {
   uint32_t cdw, max_dw, reserved_dw;
   uint32_t *buf;
};

typedef pthread_mutex_t simple_mtx_t;
#define simple_mtx_lock(m) pthread_mutex_lock(m)
#define simple_mtx_unlock(m) pthread_mutex_unlock(m)

struct util_dynarray {
   void *data;
   size_t size, capacity;
};
static void
util_dynarray_init(struct util_dynarray *d, void *mem_ctx)
{
   (void)mem_ctx;
   memset(d, 0, sizeof(*d));
}
static void
util_dynarray_fini(struct util_dynarray *d)
{
   free(d->data);
   memset(d, 0, sizeof(*d));
}
static void *
util_dynarray_grow_bytes(struct util_dynarray *d, size_t bytes)
{
   if (d->size + bytes > d->capacity) {
      const size_t capacity = MAX2(d->capacity * 2, d->size + bytes);
      void *data = realloc(d->data, capacity);
      if (!data)
         return NULL;
      d->data = data;
      d->capacity = capacity;
   }
   void *at = (char *)d->data + d->size;
   d->size += bytes;
   return at;
}
#define util_dynarray_clear(d) ((d)->size = 0)
#define util_dynarray_grow(d, type, n) ((type *)util_dynarray_grow_bytes((d), sizeof(type) * (n)))
#define util_dynarray_top(d, type) (*(type *)((char *)(d)->data + (d)->size - sizeof(type)))
#define util_dynarray_pop(d, type) (*(type *)((char *)(d)->data + ((d)->size -= sizeof(type))))
#define util_dynarray_num_elements(d, type) ((d)->size / sizeof(type))
#define util_dynarray_element(d, type, i) ((type *)(d)->data + (i))
#define util_dynarray_foreach(d, type, elem) for (type *elem = (type *)(d)->data; elem < (type *)((char *)(d)->data + (d)->size); elem++)

struct radv_ps5_winsys {
   struct radeon_winsys base;
   struct {
      struct {
         uint32_t ib_pad_dw_mask;
      } ip[AMD_NUM_IP_TYPES];
   } info;
   simple_mtx_t cs_spare_lock;
   struct util_dynarray cs_spare;
   uint64_t cs_spare_bytes;
   bool venus; /* labelled a Venus context's device (ps5wl_radv_label_device) */
   bool arena; /* the GPU server's device (radv_ps5_arena_device) */
};
static struct radv_ps5_winsys *
radv_ps5_winsys(struct radeon_winsys *base)
{
   return (struct radv_ps5_winsys *)base;
}
void radv_ps5_cs_spare_free(struct radv_ps5_winsys *ws);

/* The cut code's allocations, counted: heap bytes held, word buffers made (an allocation of 8 KiB or more), heap buffers of 64 KiB or more;
 * and the arena's bytes held and buffers made. Each block's header says which it is: a block given back to the wrong one aborts. */
static int64_t held_bytes, word_mallocs, big_mallocs, arena_bytes, arena_allocs;
#define HEAP_TAG 0x48454150u
#define ARENA_TAG 0x4152454eu
static void *
tagged_alloc(size_t bytes, uint32_t tag)
{
   size_t *p = malloc(bytes + 16);
   if (!p)
      return NULL;
   p[0] = bytes;
   p[1] = tag;
   return (char *)p + 16;
}
static size_t
tagged_release(void *p, uint32_t tag)
{
   size_t *const base = (size_t *)((char *)p - 16);
   if (base[1] != tag) {
      fprintf(stderr, "FAIL: %s block given back to the %s\n", base[1] == ARENA_TAG ? "an arena" : "a heap", tag == ARENA_TAG ? "arena" : "heap");
      abort();
   }
   const size_t bytes = base[0];
   free(base);
   return bytes;
}
static void *
counted_malloc(size_t bytes)
{
   void *const p = tagged_alloc(bytes, HEAP_TAG);
   if (!p)
      return NULL;
   __atomic_add_fetch(&held_bytes, (int64_t)bytes, __ATOMIC_RELAXED);
   if (bytes >= 8192)
      __atomic_add_fetch(&word_mallocs, 1, __ATOMIC_RELAXED);
   if (bytes >= 65536)
      __atomic_add_fetch(&big_mallocs, 1, __ATOMIC_RELAXED);
   return p;
}
void *radv_ps5_arena_words_alloc(uint64_t bytes);
void radv_ps5_arena_words_free(void *words, uint64_t bytes);
void *
radv_ps5_arena_words_alloc(uint64_t bytes)
{
   bytes = (bytes + 0xffff) & ~(uint64_t)0xffff;
   void *const p = tagged_alloc(bytes, ARENA_TAG);
   if (p) {
      __atomic_add_fetch(&arena_bytes, (int64_t)bytes, __ATOMIC_RELAXED);
      __atomic_add_fetch(&arena_allocs, 1, __ATOMIC_RELAXED);
   }
   return p;
}
void
radv_ps5_arena_words_free(void *words, uint64_t bytes)
{
   const size_t held = tagged_release(words, ARENA_TAG);
   if (held != ((bytes + 0xffff) & ~(uint64_t)0xffff)) {
      fprintf(stderr, "FAIL: an arena block of %zu bytes given back as %llu\n", held, (unsigned long long)bytes);
      abort();
   }
   __atomic_sub_fetch(&arena_bytes, (int64_t)held, __ATOMIC_RELAXED);
}
static void *
counted_calloc(size_t n, size_t size)
{
   void *p = counted_malloc(n * size);
   if (p)
      memset(p, 0, n * size);
   return p;
}
static void
counted_free(void *p)
{
   if (!p)
      return;
   __atomic_sub_fetch(&held_bytes, (int64_t)tagged_release(p, HEAP_TAG), __ATOMIC_RELAXED);
}
#define malloc(n) counted_malloc(n)
#define calloc(n, s) counted_calloc(n, s)
#define free(p) counted_free(p)

#include STRUCT_CUT
#include CS_CUT

#undef malloc
#undef calloc
#undef free

static int failures;
#define CHECK(c, ...)                                                                                                                      \
   do {                                                                                                                                    \
      if (!(c)) {                                                                                                                          \
         failures++;                                                                                                                       \
         printf("FAIL line %d: %s: ", __LINE__, #c);                                                                                     \
         printf(__VA_ARGS__);                                                                                                              \
         printf("\n");                                                                                                                     \
      }                                                                                                                                    \
   } while (0)

static void
init_ws(struct radv_ps5_winsys *ws)
{
   memset(ws, 0, sizeof(*ws));
   pthread_mutex_init(&ws->cs_spare_lock, NULL);
   ws->info.ip[AMD_IP_GFX].ib_pad_dw_mask = 7;
}

static uint64_t
stream_bytes(struct radv_ps5_cs *cs)
{
   uint64_t bytes = (uint64_t)cs->base.max_dw * 4;
   util_dynarray_foreach (&cs->chunks, struct radv_ps5_cs_chunk, chunk)
      bytes += (uint64_t)chunk->max_dw * 4;
   return bytes;
}

/* Appends count words numbered from first, in packets of up to 64 words that each check for space first, as RADV writes them. */
static void
record(struct radv_ps5_cs *cs, uint32_t first, uint32_t count)
{
   while (count) {
      const uint32_t n = MIN2(count, 64u);
      if (cs->base.max_dw - cs->base.cdw < n)
         radv_ps5_cs_grow(&cs->base, n);
      for (uint32_t i = 0; i < n; i++)
         cs->base.buf[cs->base.cdw++] = first++;
      cs->base.reserved_dw = MAX2(cs->base.reserved_dw, cs->base.cdw);
      count -= n;
   }
}

/* The stream's words in order are first, first + 1, ...; returns how many. */
static uint32_t
words_in_order(struct radv_ps5_cs *cs, uint32_t first, bool *ordered)
{
   uint32_t n = 0;
   *ordered = true;
   util_dynarray_foreach (&cs->chunks, struct radv_ps5_cs_chunk, chunk) {
      for (uint32_t i = 0; i < chunk->cdw; i++, n++)
         *ordered &= chunk->words[i] == first + n;
   }
   for (uint32_t i = 0; i < cs->base.cdw; i++, n++)
      *ordered &= cs->base.buf[i] == first + n;
   return n;
}

static void *
recorder(void *arg)
{
   struct radv_ps5_winsys *const ws = arg;
   for (int round = 0; round < 200; round++) {
      struct radv_ps5_cs *const cs = radv_ps5_cs(radv_ps5_cs_create(&ws->base, AMD_IP_GFX, false));
      if (!cs)
         return (void *)1;
      for (int frame = 0; frame < 3; frame++) {
         record(cs, 0, 1000u + (uint32_t)(round * 997 + frame * 7919) % 200000u);
         radv_ps5_cs_split(&cs->base);
         record(cs, 0, 100);
         radv_ps5_cs_reset(&cs->base);
      }
      radv_ps5_cs_destroy(&cs->base);
   }
   return NULL;
}

int
main(void)
{
   struct radv_ps5_winsys ws;
   init_ws(&ws);

   /* 1. A new stream. */
   struct radv_ps5_cs *cs = radv_ps5_cs(radv_ps5_cs_create(&ws.base, AMD_IP_GFX, false));
   CHECK(cs && cs->base.max_dw * 4 <= 8192, "a new stream holds %u bytes", cs ? cs->base.max_dw * 4 : 0);
   printf("new stream: %u bytes\n", cs->base.max_dw * 4);

   /* 2. Ten splits, each after a few words. */
   const uint32_t first_dw = cs->base.max_dw;
   for (int i = 0; i < 10; i++) {
      record(cs, 0, 100);
      radv_ps5_cs_split(&cs->base);
   }
   CHECK(cs->base.max_dw == first_dw, "after ten splits the chunk has %u words, the first had %u", cs->base.max_dw, first_dw);
   CHECK(stream_bytes(cs) == 11ull * first_dw * 4, "ten splits hold %llu bytes", (unsigned long long)stream_bytes(cs));
   unsigned starts = 0;
   util_dynarray_foreach (&cs->chunks, struct radv_ps5_cs_chunk, chunk)
      starts += chunk->starts_submission;
   CHECK(starts == 9 && cs->buf_starts_submission, "%u closed chunks start a submission", starts);
   printf("ten splits after 100 words each: %llu bytes\n", (unsigned long long)stream_bytes(cs));

   /* 3. Growth, then a reset. */
   radv_ps5_cs_reset(&cs->base);
   record(cs, 7, 600000);
   bool ordered;
   CHECK(words_in_order(cs, 7, &ordered) == 600000 && ordered, "600,000 words recorded across chunks out of order or lost");
   CHECK(cs->base.max_dw <= 256u * 1024, "a chunk of %u words", cs->base.max_dw);
   radv_ps5_cs_reset(&cs->base);
   CHECK(cs->base.max_dw * 4 <= 8192 && !cs->chunks.size, "after a reset the stream holds %llu bytes", (unsigned long long)stream_bytes(cs));
   printf("grown to 600,000 words, then reset: %llu bytes held by the stream, %llu spare\n", (unsigned long long)stream_bytes(cs),
          (unsigned long long)ws.cs_spare_bytes);
   radv_ps5_cs_destroy(&cs->base);
   radv_ps5_cs_spare_free(&ws);
   CHECK(held_bytes == 0, "%lld bytes left", (long long)held_bytes);

   /* 4. Only big spares: a new stream still starts small. */
   init_ws(&ws);
   radv_ps5_cs_spare_give(&ws, counted_malloc(1u << 20), 256u * 1024, false);
   cs = radv_ps5_cs(radv_ps5_cs_create(&ws.base, AMD_IP_GFX, false));
   CHECK(cs->base.max_dw * 4 <= 8192, "with a 1 MiB spare a new stream holds %u bytes", cs->base.max_dw * 4);
   radv_ps5_cs_destroy(&cs->base);
   radv_ps5_cs_spare_free(&ws);
   CHECK(held_bytes == 0, "%lld bytes left", (long long)held_bytes);

   /* 5. 64 streams of 600,000 words each, all destroyed. */
   init_ws(&ws);
   struct radv_ps5_cs *many[64];
   uint64_t peak = 0;
   for (int i = 0; i < 64; i++) {
      many[i] = radv_ps5_cs(radv_ps5_cs_create(&ws.base, AMD_IP_GFX, false));
      record(many[i], 0, 600000);
      peak += stream_bytes(many[i]);
   }
   for (int i = 0; i < 64; i++)
      radv_ps5_cs_destroy(&many[i]->base);
   CHECK(ws.cs_spare_bytes <= (16u << 20), "the device keeps %llu spare bytes", (unsigned long long)ws.cs_spare_bytes);
   CHECK(held_bytes <= (int64_t)(17u << 20), "%lld bytes held after every stream is gone", (long long)held_bytes);
   printf("64 streams held %llu MiB; destroyed: %llu MiB spare, %lld MiB allocated\n", (unsigned long long)(peak >> 20),
          (unsigned long long)(ws.cs_spare_bytes >> 20), (long long)(held_bytes >> 20));
   const int64_t mallocs = word_mallocs;
   cs = radv_ps5_cs(radv_ps5_cs_create(&ws.base, AMD_IP_GFX, false));
   record(cs, 0, 100000);
   CHECK(word_mallocs == mallocs, "a stream of 100,000 words made %lld new buffers with spares at hand", (long long)(word_mallocs - mallocs));

   /* 6. A secondary with a split, executed in it. */
   radv_ps5_cs_reset(&cs->base);
   struct radv_ps5_cs *child = radv_ps5_cs(radv_ps5_cs_create(&ws.base, AMD_IP_GFX, true));
   record(cs, 0, 50);
   record(child, 50, 5000);
   radv_ps5_cs_split(&child->base);
   record(child, 5050, 5000);
   radv_ps5_cs_execute_secondary(&cs->base, &child->base, false);
   CHECK(words_in_order(cs, 0, &ordered) == 10050 && ordered, "the secondary's words did not land in order");
   starts = cs->buf_starts_submission;
   util_dynarray_foreach (&cs->chunks, struct radv_ps5_cs_chunk, chunk)
      starts += chunk->starts_submission;
   CHECK(starts == 1, "%u splits in the parent", starts);
   radv_ps5_cs_destroy(&child->base);
   radv_ps5_cs_destroy(&cs->base);

   /* 7. Four threads on one device. */
   pthread_t threads[4];
   for (int i = 0; i < 4; i++)
      pthread_create(&threads[i], NULL, recorder, &ws);
   for (int i = 0; i < 4; i++) {
      void *result;
      pthread_join(threads[i], &result);
      CHECK(!result, "thread %d could not create a stream", i);
   }
   CHECK(ws.cs_spare_bytes <= (16u << 20), "the device keeps %llu spare bytes", (unsigned long long)ws.cs_spare_bytes);
   radv_ps5_cs_spare_free(&ws);
   CHECK(held_bytes == 0, "%lld bytes left after the device's spares were freed", (long long)held_bytes);

   /* 8. A Venus context's device of the GPU server: chunks of 64 KiB or more are the arena's, the rest heap; each goes back where it came
    *    from (the tagged blocks abort otherwise), through resets, spares and threads. */
   init_ws(&ws);
   ws.arena = ws.venus = true;
   CHECK(arena_bytes == 0 && held_bytes == 0, "start: %lld arena, %lld heap bytes", (long long)arena_bytes, (long long)held_bytes);
   const int64_t big_before = big_mallocs;
   cs = radv_ps5_cs(radv_ps5_cs_create(&ws.base, AMD_IP_GFX, false));
   record(cs, 11, 600000);
   CHECK(words_in_order(cs, 11, &ordered) == 600000 && ordered, "600,000 words in arena chunks out of order or lost");
   const int64_t arena_peak = arena_bytes;
   CHECK(arena_allocs > 0 && big_mallocs == big_before, "%lld arena chunks, %lld heap chunks of 64 KiB or more", (long long)arena_allocs,
         (long long)(big_mallocs - big_before));
   CHECK(held_bytes < (64 << 10) + 4096, "%lld heap bytes beside the arena's", (long long)held_bytes);
   printf("Venus device: 600,000 words in %lld KiB of arena, %lld bytes of heap\n", (long long)(arena_peak >> 10), (long long)held_bytes);
   radv_ps5_cs_reset(&cs->base);
   record(cs, 0, 300000);
   radv_ps5_cs_destroy(&cs->base);
   for (int i = 0; i < 4; i++)
      pthread_create(&threads[i], NULL, recorder, &ws);
   for (int i = 0; i < 4; i++)
      pthread_join(threads[i], NULL);
   radv_ps5_cs_spare_free(&ws);
   CHECK(arena_bytes == 0 && held_bytes == 0, "left: %lld arena, %lld heap bytes", (long long)arena_bytes, (long long)held_bytes);

   /* 9. The server's Zink device (arena, not Venus) and the compositor's: heap only. */
   for (int venus = 0; venus < 2; venus++) {
      init_ws(&ws);
      ws.arena = !venus;
      ws.venus = venus;
      const int64_t arena_before = arena_allocs;
      cs = radv_ps5_cs(radv_ps5_cs_create(&ws.base, AMD_IP_GFX, false));
      record(cs, 0, 300000);
      radv_ps5_cs_destroy(&cs->base);
      radv_ps5_cs_spare_free(&ws);
      CHECK(arena_allocs == arena_before, "a %s device took %lld arena chunks", venus ? "non-server" : "Zink",
            (long long)(arena_allocs - arena_before));
   }

   printf("radv-cs-chunks: %s\n", failures ? "FAILED" : "passed");
   return failures != 0;
}
