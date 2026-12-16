/* Patch 0073 host test: the stall dump's PM4 decoder, histogram, shader/wait/IB extraction and line cap.
 * Run the full ordered Mesa prepare first, then from the frontend root, on kvmhost:
 *    cc -O1 -Wall -Werror -I build/mesa/sources/mesa-26.2.0/src/amd/vulkan/winsys/ps5 \
 *       deps/mesa/tests/radv-stall-dump.c -o /tmp/radv-stall-dump && /tmp/radv-stall-dump */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "radv_ps5_stall_dump.h"

#define CHECK(cond) do { if (!(cond)) { fprintf(stderr, "FAIL %s:%d %s\n", __FILE__, __LINE__, #cond); exit(1); } } while (0)

#define PKT3(op, cnt) (0xc0000000u | (((cnt) & 0x3fffu) << 16) | ((uint32_t)(op) << 8))

static uint8_t *known;
static uint64_t known_bytes;

static bool
extent(void *user, uint64_t va, uint64_t *end)
{
   (void)user;
   const uint64_t start = (uint64_t)(uintptr_t)known;
   if (va < start || va - start >= known_bytes)
      return false;
   *end = start + known_bytes;
   return true;
}

static char lines[1024][320];
static unsigned line_count;

static void
collect(void *user, const char *text)
{
   (void)user;
   CHECK(line_count < 1024);
   snprintf(lines[line_count++], sizeof(lines[0]), "%s", text);
}

static unsigned
count_prefix(const char *prefix)
{
   unsigned n = 0;
   for (unsigned i = 0; i < line_count; i++)
      n += !strncmp(lines[i], prefix, strlen(prefix));
   return n;
}

static bool
has(const char *needle)
{
   for (unsigned i = 0; i < line_count; i++)
      if (strstr(lines[i], needle))
         return true;
   return false;
}

static uint32_t *
set_pgm(uint32_t *at, uint64_t va)
{
   *at++ = PKT3(0x76, 2);
   *at++ = RADV_PS5_STALL_PGM_LO;
   *at++ = (uint32_t)(va >> 8);
   *at++ = (uint32_t)(va >> 40);
   return at;
}

int
main(void)
{
   known_bytes = 8192;
   known = aligned_alloc(256, known_bytes);
   CHECK(known);
   for (unsigned i = 0; i < known_bytes; i++)
      known[i] = (uint8_t)i;
   uint32_t *const ib = (uint32_t *)(known + 4096);
   const uint64_t shader_a = (uint64_t)(uintptr_t)known;        /* 2 KiB of code in range */
   const uint64_t shader_b = (uint64_t)(uintptr_t)known + 7168; /* only 1 KiB before the end of the memory */
   const uint64_t shader_out = 0x123400; /* nowhere */
   uint32_t *const flag = (uint32_t *)(known + 6144);
   *flag = 0xdeadbeef;

   /* A chained IB: a dispatch and a set of the shader of record, then a NOP. */
   uint32_t *at = ib;
   at = set_pgm(at, shader_a);
   *at++ = PKT3(0x15, 2);
   *at++ = 1;
   *at++ = 2;
   *at++ = 3;
   *at++ = PKT3(0x10, 0);
   *at++ = 0;
   const uint32_t ib_dwords = (uint32_t)(at - ib);

   uint32_t words[512];
   at = words;
   *at++ = PKT3(0x10, 1); /* NOP */
   *at++ = 0;
   *at++ = 0;
   at = set_pgm(at, shader_a);
   at = set_pgm(at, shader_a); /* a repeat is one shader */
   at = set_pgm(at, shader_out);
   at = set_pgm(at, shader_b);
   *at++ = PKT3(0x15, 2); /* DISPATCH_DIRECT */
   *at++ = 4;
   *at++ = 5;
   *at++ = 6;
   *at++ = PKT3(0x27, 1); /* DRAW_INDEX_2 */
   *at++ = 0;
   *at++ = 0;
   *at++ = PKT3(0x58, 5); /* ACQUIRE_MEM */
   for (unsigned i = 0; i < 6; i++)
      *at++ = 0;
   *at++ = PKT3(0x3c, 5); /* WAIT_REG_MEM: memory, function ==, ref 7, mask ff */
   *at++ = 3 | (1 << 4);
   *at++ = (uint32_t)(uintptr_t)flag;
   *at++ = (uint32_t)((uint64_t)(uintptr_t)flag >> 32);
   *at++ = 7;
   *at++ = 0xff;
   *at++ = 10;
   *at++ = PKT3(0x3c, 5); /* a wait on an address nobody owns */
   *at++ = 5 | (1 << 4);
   *at++ = 0x5550;
   *at++ = 0;
   *at++ = 1;
   *at++ = 1;
   *at++ = 10;
   *at++ = PKT3(0x3f, 2); /* INDIRECT_BUFFER */
   *at++ = (uint32_t)(uintptr_t)ib;
   *at++ = (uint32_t)((uint64_t)(uintptr_t)ib >> 32);
   *at++ = ib_dwords | (1u << 23);
   *at++ = PKT3(0x49, 6); /* RELEASE_MEM */
   for (unsigned i = 0; i < 7; i++)
      *at++ = 0;
   *at++ = 0x80000000u; /* type 2 filler */
   *at++ = PKT3(0x69, 1); /* SET_CONTEXT_REG */
   *at++ = 0;
   *at++ = 0;
   const uint32_t count = (uint32_t)(at - words);

   struct radv_ps5_pm4_scan scan;
   radv_ps5_pm4_scan(&scan, words, count);
   CHECK(scan.nop == 1 && scan.setsh == 4 && scan.dispatch == 1 && scan.draw == 1 && scan.acquire == 1);
   CHECK(scan.wait == 2 && scan.ib == 1 && scan.release == 1 && scan.setctx == 1 && scan.nontype3 == 1);
   CHECK(scan.total == 13 && scan.walked == count && !scan.truncated);
   CHECK(scan.shader[0] == shader_b && scan.shader[1] == shader_out);
   CHECK(scan.wait_total == 2 && scan.waits[0].ref == 7 && scan.waits[0].mask == 0xff);
   CHECK(scan.ib_total == 1 && scan.ibs[0].addr == (uint64_t)(uintptr_t)ib && scan.ibs[0].dwords == ib_dwords);

   struct radv_ps5_stall_env env = {.line = collect, .extent = extent};
   radv_ps5_stall_dump(&env, words, count);
   CHECK(line_count == env.lines && env.lines <= RADV_PS5_STALL_MAX_LINES);
   CHECK(count_prefix("radv/ps5: stall pkts total=13 n_dispatch=1 n_draw=1 n_wait=2 n_acquire=1 n_release=1 n_setsh=4 ") == 1);
   CHECK(count_prefix("radv/ps5: stall pkt i=") == 13);
   CHECK(has("name=SET_SH_REG cnt=2 w1=0x0000020c"));
   CHECK(has("name=WAIT_REG_MEM") && has("name=INDIRECT_BUFFER") && has("name=RELEASE_MEM"));
   CHECK(has("ref=0x00000007 mask=0x000000ff func=3(==) now=0xdeadbeef"));
   CHECK(has("func=5(>=) now=unreadable"));
   CHECK(has("stall ib off=") && has("decoded="));
   CHECK(has("stall pkts ib total=3 "));
   CHECK(has("stall pkt ib i=0 off=0 op=0x76 name=SET_SH_REG"));
   /* shader_b is cut at the end of its memory (1 KiB = 32 lines); shader_out is not winsys memory; shader_a (2 KiB) is not among the last two. */
   /* Every wait is printed; the unmet one (flag 0xdeadbeef != 7) gets the 48-packet lead-in and a flush probe with its whole line. */
   CHECK(count_prefix("radv/ps5: stall wait off=") == 2);
   CHECK(has("now=0xdeadbeef met=0"));
   CHECK(count_prefix("radv/ps5: stall pkt pre i=") == 8);
   CHECK(count_prefix("radv/ps5: stall flushprobe ") == 1 && has("pre=0xdeadbeef post=0xdeadbeef changed=0"));
   CHECK(count_prefix("radv/ps5: stall flushline ") == 1);
   CHECK(count_prefix("radv/ps5: stall shader va=") == 32 + 1);
   char want[96];
   snprintf(want, sizeof(want), "stall shader va=0x%llx not in winsys memory", (unsigned long long)shader_out);
   CHECK(has(want));
   snprintf(want, sizeof(want), "stall shader va=0x%llx off=0x0 %02x%02x", (unsigned long long)shader_b, (unsigned)known[7168],
            (unsigned)known[7169]);
   CHECK(has(want));

   /* Both of the last two inside memory: 64 lines for the 2 KiB one. */
   line_count = 0;
   env = (struct radv_ps5_stall_env){.line = collect, .extent = extent};
   uint32_t two[16];
   at = set_pgm(two, shader_b);
   at = set_pgm(at, shader_a);
   radv_ps5_stall_dump(&env, two, (uint32_t)(at - two));
   CHECK(count_prefix("radv/ps5: stall shader va=") == 32 + 64);
   snprintf(want, sizeof(want), "stall shader va=0x%llx off=0x7e0 ", (unsigned long long)shader_a);
   CHECK(has(want));

   /* A stream whose only shader write is inside its chained IB still shows that shader. */
   line_count = 0;
   env = (struct radv_ps5_stall_env){.line = collect, .extent = extent};
   uint32_t only_ib[4] = {PKT3(0x3f, 2), (uint32_t)(uintptr_t)ib, (uint32_t)((uint64_t)(uintptr_t)ib >> 32), ib_dwords};
   radv_ps5_stall_dump(&env, only_ib, 4);
   CHECK(count_prefix("radv/ps5: stall shader va=") == 64);

   /* A packet that runs past the end is flagged and the words before it still count. */
   uint32_t cut[4] = {PKT3(0x10, 0), 0, PKT3(0x15, 2), 1};
   radv_ps5_pm4_scan(&scan, cut, 4);
   CHECK(scan.truncated && scan.nop == 1 && scan.dispatch == 1 && scan.walked == 4);

   /* A long stream: the tail is the newest 40 packets, and the output never passes the cap. */
   static uint32_t big[4096];
   for (unsigned i = 0; i < 4096; i += 2) {
      big[i] = PKT3(0x10, 0);
      big[i + 1] = i;
   }
   line_count = 0;
   env = (struct radv_ps5_stall_env){.line = collect, .extent = extent};
   radv_ps5_stall_dump(&env, big, 4096);
   CHECK(count_prefix("radv/ps5: stall pkt i=") == RADV_PS5_STALL_TAIL);
   CHECK(has("stall pkt i=2047 off=4094 "));
   CHECK(!has("stall pkt i=2007 "));
   CHECK(count_prefix("radv/ps5: stall wait off=") == 0);
   CHECK(has("stall pkt i=2008 "));

   /* Shader-heavy stream: nothing past the cap, and a cap line says so. */
   line_count = 0;
   env = (struct radv_ps5_stall_env){.line = collect, .extent = extent};
   for (unsigned i = 0; i < RADV_PS5_STALL_MAX_LINES + 100; i++)
      radv_ps5_stall_emit(&env, "radv/ps5: stall filler %u", i);
   CHECK(env.lines == RADV_PS5_STALL_MAX_LINES && line_count == RADV_PS5_STALL_MAX_LINES + 1);
   CHECK(!strcmp(lines[RADV_PS5_STALL_MAX_LINES], "radv/ps5: stall dump line cap reached"));

   puts("ok");
   free(known);
   return 0;
}
