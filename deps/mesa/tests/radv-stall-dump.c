/* Patch 0073 host test: the stall dump's PM4 decoder, histogram, shader/wait/IB extraction and line cap.
 * Run the full ordered Mesa prepare first, then from the frontend root, on kvmhost:
 *    cc -O1 -Wall -Werror -I build/mesa/sources/mesa-26.2.0/src/amd/vulkan/winsys/ps5 \
 *       deps/mesa/tests/radv-stall-dump.c -o /tmp/radv-stall-dump && /tmp/radv-stall-dump */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>

#include "radv_ps5_stall_dump.h"

#define CHECK(cond) do { if (!(cond)) { fprintf(stderr, "FAIL %s:%d %s\n", __FILE__, __LINE__, #cond); exit(1); } } while (0)

#define PKT3(op, cnt) (0xc0000000u | (((cnt) & 0x3fffu) << 16) | ((uint32_t)(op) << 8))

static uint8_t *known;
static uint64_t known_bytes;

static uint64_t mem_base, mem_bytes; /* a second region of winsys memory, at a fixed address (the memory a user-data pair points at) */

static bool
extent(void *user, uint64_t va, uint64_t *end)
{
   (void)user;
   if (mem_bytes && va >= mem_base && va - mem_base < mem_bytes) {
      *end = mem_base + mem_bytes;
      return true;
   }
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

static uint32_t *
set_gfx_pgm(uint32_t *at, uint32_t reg, uint64_t va)
{
   *at++ = PKT3(0x76, 2);
   *at++ = reg;
   *at++ = (uint32_t)(va >> 8);
   *at++ = (uint32_t)(va >> 40);
   return at;
}

/* One SET_SH_REG of one register, as RADV writes a LO register. */
static uint32_t *
set_sh1(uint32_t *at, uint32_t reg, uint32_t value)
{
   *at++ = PKT3(0x76, 1);
   *at++ = reg;
   *at++ = value;
   return at;
}

static uint32_t *
draw_index_2(uint32_t *at, uint32_t index_count)
{
   *at++ = PKT3(0x27, 4);
   *at++ = 0;
   *at++ = 0;
   *at++ = 0;
   *at++ = index_count;
   *at++ = 2;
   return at;
}

static uint32_t *
wait_equal(uint32_t *at, const uint32_t *slot, uint32_t ref)
{
   *at++ = PKT3(0x3c, 5);
   *at++ = 3 | (1 << 4);
   *at++ = (uint32_t)(uintptr_t)slot;
   *at++ = (uint32_t)((uint64_t)(uintptr_t)slot >> 32);
   *at++ = ref;
   *at++ = 0xffffffffu;
   *at++ = 10;
   return at;
}


/* Patch 0092: a fake table of live buffers and a fake ring of destroyed ones. */
static bool fake_live;         /* a live buffer covers 0x4054e00000 + 0x200000 */
static bool fake_freed_on;     /* a destroyed one is returned for a query that starts at 0x4054e70000 */
static struct radv_ps5_stall_free fake_freed;
static unsigned freed_queries;

static bool
fake_bo_lookup(void *user, uint64_t va, struct radv_ps5_stall_bo *bo)
{
   (void)user;
   if (!fake_live || va < UINT64_C(0x4054e00000) || va >= UINT64_C(0x4054e00000) + 0x200000)
      return false;
   *bo = (struct radv_ps5_stall_bo){.start = UINT64_C(0x4054e00000), .bytes = 0x200000, .alloc_seq = 100};
   return true;
}

static unsigned
fake_bo_freed(void *user, uint64_t lo, uint64_t hi, struct radv_ps5_stall_free *out, unsigned max)
{
   (void)user;
   if (lo != UINT64_C(0x4054e70000) || !fake_freed_on || !max)
      return 0;
   CHECK(hi == lo + 0xc000); /* the register after the pair, 0xbff0, plus 16: a fill's last offset and its store */
   freed_queries++;
   out[0] = fake_freed;
   return 1;
}

static void
run_gap_dump(const uint32_t *stream, uint32_t count)
{
   struct radv_ps5_stall_env env = {.line = collect,
                                    .extent = extent,
                                    .address32_hi = 2,
                                    .bo_lookup = fake_bo_lookup,
                                    .bo_freed = fake_bo_freed,
                                    .stuck_seq = 59436};
   line_count = 0;
   radv_ps5_stall_dump(&env, stream, count);
   CHECK(line_count == env.lines && env.lines <= RADV_PS5_STALL_MAX_LINES);
}
static uint32_t *probe_slot;
static uint32_t probe_value;

static void
probe_sleep(void *user, uint32_t us)
{
   (void)user;
   CHECK(us == RADV_PS5_STALL_PROBE_US);
   if (probe_slot)
      *probe_slot = probe_value; /* the GPU moves while the dump sleeps */
}

static uint64_t
probe_progress(void *user)
{
   (void)user;
   return 7;
}

/* A run of bytes as lower-case hex. */
static void
hex_of(char *out, const uint8_t *bytes, unsigned n)
{
   for (unsigned i = 0; i < n; i++)
      snprintf(out + 2 * i, 3, "%02x", bytes[i]);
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

   /* Flush-fence groups and the gap. Slot A has completed its group (references 1..2), slot B is inside its group (10..12, at 10) and slot C has not
    * reached its first reference (5, at 4): the CP is between B's waits 10 and 11, and only what is drawn there counts. */
   {
      uint32_t *const slot_a = (uint32_t *)(known + 3072);
      uint32_t *const slot_b = (uint32_t *)(known + 3136);
      uint32_t *const slot_c = (uint32_t *)(known + 3200);
      *slot_a = 2;
      *slot_b = 10;
      *slot_c = 4;
      static uint32_t stream[512];
      at = stream;
      at = set_gfx_pgm(at, 0x008, 0x10000);
      at = set_gfx_pgm(at, 0x048, 0x20000);
      at = draw_index_2(at, 100); /* before the gap: not counted */
      at = wait_equal(at, slot_a, 1);
      at = wait_equal(at, slot_a, 2);
      const uint32_t lo = (uint32_t)(at - stream);
      at = wait_equal(at, slot_b, 10);
      at = draw_index_2(at, 300);
      at = set_gfx_pgm(at, 0x008, 0x30000); /* a second pixel shader for the next draw */
      at = draw_index_2(at, 500);
      at = set_pgm(at, 0x5000);
      *at++ = PKT3(0x15, 3); /* DISPATCH_DIRECT */
      *at++ = 4;
      *at++ = 5;
      *at++ = 6;
      *at++ = 1;
      const uint32_t hi = (uint32_t)(at - stream);
      at = wait_equal(at, slot_b, 11);
      at = wait_equal(at, slot_b, 12);
      at = wait_equal(at, slot_c, 5);
      const uint32_t stream_count = (uint32_t)(at - stream);

      line_count = 0;
      env = (struct radv_ps5_stall_env){.line = collect, .extent = extent};
      radv_ps5_stall_dump(&env, stream, stream_count);
      CHECK(line_count == env.lines && env.lines <= RADV_PS5_STALL_MAX_LINES);
      char groups_line[192];
      snprintf(groups_line, sizeof(groups_line), "stall groups total=3 done=1 open=1 not_reached=1 unreadable=0 first_open=1 gap_lo=%u gap_hi=%u", lo, hi);
      CHECK(has(groups_line));
      CHECK(has("stall group #0 ") && has("state=done") && has("state=open") && has("state=not_reached"));
      CHECK(has("stall gap lo=") && has(" draws=2 dispatches=1 ") && has(" pipes=2 pipe_overflow=0 tess_draws=0 gs_draws=0 max_count=500 sum_count=800 compute_shaders=1"));
      CHECK(count_prefix("radv/ps5: stall gap pipe #") == 2);
      CHECK(has("stall gap pipe #0 n=1 ") && has("ps=0x10000 vs=0x20000") && has("ps=0x30000 vs=0x20000"));
      CHECK(has("stall gap cs #0 n=1 va=0x5000 max_grid=4x5x6"));
      CHECK(count_prefix("radv/ps5: stall gap first i=") == 3 && count_prefix("radv/ps5: stall gap last i=") == 3);
      CHECK(has("stall gap first i=0 off=") && has("name=DRAW_INDEX_2") && has("name=DISPATCH_DIRECT"));
      /* The lead-in ends at the gap's end, not at the first == wait that fails. */
      snprintf(want, sizeof(want), "stall before first unsatisfied wait (off=%u)", hi);
      CHECK(has(want));
      CHECK(count_prefix("radv/ps5: stall progress ") == 0); /* no sleep hook: no probe */

      /* The progress probe: a slot that moves while the dump sleeps is a GPU that is slow, one that does not is stuck. */
      probe_slot = NULL;
      line_count = 0;
      env = (struct radv_ps5_stall_env){.line = collect, .extent = extent, .sleep_us = probe_sleep, .progress = probe_progress};
      radv_ps5_stall_dump(&env, stream, stream_count);
      CHECK(has("stall progress dt_us=250000 slots=3 changed=0 completed=7->7 verdict=stuck"));
      probe_slot = slot_b;
      probe_value = 11;
      line_count = 0;
      env = (struct radv_ps5_stall_env){.line = collect, .extent = extent, .sleep_us = probe_sleep, .progress = probe_progress};
      radv_ps5_stall_dump(&env, stream, stream_count);
      CHECK(has("stall progress slot addr=") && has("0x0000000a->0x0000000b"));
      CHECK(has("stall progress dt_us=250000 slots=3 changed=1 completed=7->7 verdict=progressing"));

      /* The short form: the groups and the probe, no gap walk. Slot B is at 11 now: the gap moved to between its waits 11 and 12. */
      probe_slot = NULL;
      line_count = 0;
      env = (struct radv_ps5_stall_env){.line = collect, .extent = extent, .sleep_us = probe_sleep, .progress = probe_progress};
      radv_ps5_stall_recheck(&env, stream, stream_count);
      CHECK(has("stall groups total=3 done=1 open=1 not_reached=1 ") && has("stall progress dt_us=250000 slots=3 changed=0 "));
      CHECK(count_prefix("radv/ps5: stall gap ") == 0 && count_prefix("radv/ps5: stall pkt") == 0);
      *slot_b = 10;
   }

   /* Patch 0088: the shader registers one at a time, as RADV writes them (a LO register alone, the HI half in a packet of its own or not at
    * all), the compute user SGPRs and what they point at. Slot A has completed its group, slot B is at the first of its two references: the gap
    * is between B's waits 3 and 4. */
   {
      uint32_t *const slot_a = (uint32_t *)(known + 3328);
      uint32_t *const slot_b = (uint32_t *)(known + 3392);
      *slot_a = 2;
      *slot_b = 3;
      static uint32_t stream[512];
      at = stream;
      at = set_sh1(at, 0x048, 0x200); /* VS 0x20000, LO alone, before the gap */
      at = wait_equal(at, slot_a, 1);
      at = wait_equal(at, slot_a, 2);
      const uint32_t lo = (uint32_t)(at - stream);
      at = wait_equal(at, slot_b, 3);
      at = set_sh1(at, 0x008, 0x300); /* PS 0x30000 */
      at = set_sh1(at, 0x0c8, 0x400); /* ES 0x40000 ... */
      at = set_sh1(at, 0x0c9, 0);     /* ... and its HI half in a packet of its own */
      at = set_sh1(at, 0x20d, 1);     /* compute: HI first, then LO alone: (1 << 32 | 0x7000) << 8 = 0x10000700000 */
      at = set_sh1(at, 0x20c, 0x7000);
      *at++ = PKT3(0x76, 2); /* COMPUTE_USER_DATA_0, 1: a pointer into the known memory and a small number */
      *at++ = RADV_PS5_STALL_CS_USER_REG;
      *at++ = (uint32_t)(uintptr_t)(known + 512);
      *at++ = 0x1234;
      *at++ = PKT3(0x15, 3); /* DISPATCH_DIRECT 2x3x4, initiator 1 */
      *at++ = 2;
      *at++ = 3;
      *at++ = 4;
      *at++ = 1;
      at = draw_index_2(at, 64);
      at = set_sh1(at, 0x008, 0x500); /* PS 0x50000 */
      at = draw_index_2(at, 128);
      const uint32_t hi = (uint32_t)(at - stream);
      at = wait_equal(at, slot_b, 4);
      const uint32_t stream_count = (uint32_t)(at - stream);

      radv_ps5_pm4_scan(&scan, stream, stream_count);
      CHECK(scan.shader[0] == UINT64_C(0x10000700000) && !scan.shader[1] && scan.shader_writes == 1);

      line_count = 0;
      env = (struct radv_ps5_stall_env){
         .line = collect, .extent = extent, .address32_hi = (uint32_t)((uint64_t)(uintptr_t)known >> 32)};
      radv_ps5_stall_dump(&env, stream, stream_count);
      CHECK(line_count == env.lines && env.lines <= RADV_PS5_STALL_MAX_LINES);
      char groups_line[192];
      snprintf(groups_line, sizeof(groups_line), "stall groups total=2 done=1 open=1 not_reached=0 unreadable=0 first_open=1 gap_lo=%u gap_hi=%u", lo, hi);
      CHECK(has(groups_line));
      /* The pipelines carry the ES shader and the compute shader their LO writes set. */
      CHECK(has("stall gap pipe #0 n=1 ") && has("ps=0x30000 vs=0x20000 gs=0x0 es=0x40000 hs=0x0 ls=0x0"));
      CHECK(has("ps=0x50000 vs=0x20000 gs=0x0 es=0x40000 hs=0x0 ls=0x0"));
      CHECK(has("stall gap cs #0 n=1 va=0x10000700000 max_grid=2x3x4"));
      /* The first and the last draw: their pixel and vertex-side shaders and counts. */
      CHECK(count_prefix("radv/ps5: stall gap draw ") == 2);
      CHECK(has("stall gap draw first i=1 off=") && has("name=DRAW_INDEX_2 count=64 ps=0x30000 vs=0x20000 gs=0x0 es=0x40000 hs=0x0 ls=0x0"));
      CHECK(has("stall gap draw last i=2 off=") && has("name=DRAW_INDEX_2 count=128 ps=0x50000 vs=0x20000 gs=0x0 es=0x40000 hs=0x0 ls=0x0"));
      /* The dispatch that opens the gap: grid, shader, user SGPRs and what the pointer one points at. */
      CHECK(count_prefix("radv/ps5: stall gap dispatch first i=0 off=") == 1);
      CHECK(has("name=DISPATCH_DIRECT grid=2x3x4 init=0x00000001 cs=0x10000700000 code=not_in_winsys"));
      char text[192];
      snprintf(text, sizeof(text), "stall gap dispatch user mask=0x0003 u0=0x%08x u1=0x00001234", (uint32_t)(uintptr_t)(known + 512));
      CHECK(has(text));
      CHECK(count_prefix("radv/ps5: stall gap dispatch ptr ") == 2);
      snprintf(text, sizeof(text), "stall gap dispatch ptr u0=0x%08x addr=0x%llx 03020100 07060504 0b0a0908 0f0e0d0c",
               (uint32_t)(uintptr_t)(known + 512), (unsigned long long)(uintptr_t)(known + 512));
      CHECK(has(text));
      CHECK(has("stall gap dispatch ptr u1=0x00001234 addr=0x") && has("not in winsys memory"));
      CHECK(has("stall shader va=0x10000700000 not in winsys memory"));

      /* A stream that wrote no user SGPR says so, and one without a dispatch or a draw prints none of these lines. */
      uint32_t bare[32];
      at = bare;
      at = wait_equal(at, slot_a, 1);
      at = wait_equal(at, slot_a, 2);
      at = wait_equal(at, slot_b, 3);
      *at++ = PKT3(0x15, 3);
      *at++ = 1;
      *at++ = 1;
      *at++ = 1;
      *at++ = 1;
      at = wait_equal(at, slot_b, 4);
      line_count = 0;
      env = (struct radv_ps5_stall_env){.line = collect, .extent = extent};
      radv_ps5_stall_dump(&env, bare, (uint32_t)(at - bare));
      CHECK(has("stall gap dispatch first i=0 ") && has("cs=0x0 code=not_in_winsys"));
      CHECK(has("stall gap dispatch user mask=0x0000 (no user SGPR written before it)"));
      CHECK(count_prefix("radv/ps5: stall gap draw ") == 0 && count_prefix("radv/ps5: stall gap dispatch ptr ") == 0);
      *slot_b = 0;
   }

   /* Patch 0092: the dispatch that opens the gap is a buffer fill (the shader's address is the pair u2/u3 = 0x40:54e70000, u4 its last offset,
    * u5 the value). The pair is read as a 64-bit address and looked up in the live buffers; a destroyed buffer that holds it is listed with
    * what its release waited for. */
   {
      uint32_t *const slot_a = (uint32_t *)(known + 3456);
      uint32_t *const slot_b = (uint32_t *)(known + 3520);
      *slot_a = 2;
      *slot_b = 3;
      static uint32_t stream[512];
      at = stream;
      at = wait_equal(at, slot_a, 1);
      at = wait_equal(at, slot_a, 2);
      at = wait_equal(at, slot_b, 3);
      *at++ = PKT3(0x76, 4); /* COMPUTE_USER_DATA_2..5 */
      *at++ = RADV_PS5_STALL_CS_USER_REG + 2;
      *at++ = 0x54e70000u;
      *at++ = 0x40;
      *at++ = 0xbff0;
      *at++ = 0;
      *at++ = PKT3(0x15, 3); /* DISPATCH_DIRECT 48x1x1, initiator 0x2047 */
      *at++ = 48;
      *at++ = 1;
      *at++ = 1;
      *at++ = 0x2047;
      at = wait_equal(at, slot_b, 4);
      const uint32_t stream_count = (uint32_t)(at - stream);

      /* A live buffer holds it. */
      fake_live = true;
      fake_freed_on = false;
      run_gap_dump(stream, stream_count);
      CHECK(has("stall gap dispatch user mask=0x003c u2=0x54e70000 u3=0x00000040 u4=0x0000bff0 u5=0x00000000"));
      CHECK(has("stall gap dispatch va u2/u3=0x4054e70000 span=0xc000 bo=0x4054e00000+0x200000 off=0x70000 alloc_seq=100"));
      CHECK(count_prefix("radv/ps5: stall gap dispatch freed ") == 0);
      /* The pair's registers are not read again as 32-bit pointers; u4 is, u5 (zero) is not. */
      CHECK(count_prefix("radv/ps5: stall gap dispatch ptr ") == 1);
      CHECK(has("stall gap dispatch ptr u4=0x0000bff0 addr=0x20000bff0 not in winsys memory bo=untracked"));

      /* Nothing live holds it, and a destroyed buffer that did had its memory released before the stuck submission completed. */
      fake_live = false;
      fake_freed_on = true;
      fake_freed = (struct radv_ps5_stall_free){.va = UINT64_C(0x4054e00000), .bytes = 0x200000, .alloc_seq = 100, .destroy_ms_ago = 250,
                                                .destroy_submitted = 59000, .destroy_completed = 58990, .retire_seq = 59000,
                                                .release_ms_ago = 200, .release_completed = 59010, .deferred = true, .released = true};
      freed_queries = 0;
      run_gap_dump(stream, stream_count);
      CHECK(has("stall gap dispatch va u2/u3=0x4054e70000 span=0xc000 bo=untracked"));
      CHECK(freed_queries == 1 && count_prefix("radv/ps5: stall gap dispatch freed ") == 1);
      CHECK(has("stall gap dispatch freed bo=0x4054e00000+0x200000 alloc_seq=100 destroyed_ms=250 destroy_sub=59000 destroy_cmp=58990 "
                "retire_seq=59000 deferred=1 released=1 release_ms=200 release_cmp=59010 stuck_seq=59436 waits_for_stuck=0 uaf=1"));

      /* Queued for release behind a sequence past the stuck one: waits for it, nothing released. */
      fake_freed.released = false;
      fake_freed.retire_seq = 60000;
      run_gap_dump(stream, stream_count);
      CHECK(has("retire_seq=60000 deferred=1 released=0 release_ms=- release_cmp=- stuck_seq=59436 waits_for_stuck=1 uaf=0"));

      /* Not queued yet (a registered direct buffer whose vkr resource still holds the memory). */
      fake_freed.deferred = false;
      fake_freed.retire_seq = 0;
      run_gap_dump(stream, stream_count);
      CHECK(has("deferred=0 released=0 release_ms=- release_cmp=- stuck_seq=59436 waits_for_stuck=na uaf=0"));

      /* A stream whose dispatch has no 64-bit pair prints no va line. */
      fake_freed_on = false;
      run_gap_dump(stream, stream_count);
      CHECK(count_prefix("radv/ps5: stall gap dispatch va ") == 1);
      uint32_t no_pair[32];
      at = no_pair;
      at = wait_equal(at, slot_a, 1);
      at = wait_equal(at, slot_a, 2);
      at = wait_equal(at, slot_b, 3);
      *at++ = PKT3(0x76, 2);
      *at++ = RADV_PS5_STALL_CS_USER_REG;
      *at++ = 0x1000;
      *at++ = 0x1234;
      *at++ = PKT3(0x15, 3);
      *at++ = 1;
      *at++ = 1;
      *at++ = 1;
      *at++ = 1;
      at = wait_equal(at, slot_b, 4);
      run_gap_dump(no_pair, (uint32_t)(at - no_pair));
      CHECK(count_prefix("radv/ps5: stall gap dispatch va ") == 0 && count_prefix("radv/ps5: stall gap dispatch ptr ") == 2);
      fake_live = false;
      *slot_b = 0;
   }

   /* Patch 0099: the compute shaders of the gap. Three dispatches: shader_a with three 64-bit address pairs in its user data (the first two are read
    * as memory: 256 bytes, then the 128 bytes that are left of a 4 KiB region; the third is not, the cap is two), shader_b (cut at the end of its memory:
    * 1 KiB) with a pair outside any memory, and shader_a again. Every shader's code and every first dispatch's user data are printed once. */
   {
      uint32_t *const slot_a = (uint32_t *)(known + 3584);
      uint32_t *const slot_b = (uint32_t *)(known + 3648);
      *slot_a = 2;
      *slot_b = 3;
      static uint32_t stream[512];
      at = stream;
      at = wait_equal(at, slot_a, 1);
      at = wait_equal(at, slot_a, 2);
      at = wait_equal(at, slot_b, 3);
      at = set_pgm(at, shader_a);
      *at++ = PKT3(0x76, 6); /* COMPUTE_USER_DATA_0..5: three pairs, the high halves are 0x40 */
      *at++ = RADV_PS5_STALL_CS_USER_REG;
      *at++ = 0x54e70000u;
      *at++ = 0x40;
      *at++ = 0x54e70f80u;
      *at++ = 0x40;
      *at++ = 0x54e70100u;
      *at++ = 0x40;
      *at++ = PKT3(0x15, 3);
      *at++ = 7;
      *at++ = 1;
      *at++ = 1;
      *at++ = 0x2045;
      at = set_pgm(at, shader_b);
      *at++ = PKT3(0x76, 2); /* COMPUTE_USER_DATA_0, 1: outside the region */
      *at++ = RADV_PS5_STALL_CS_USER_REG;
      *at++ = 0x54e80000u;
      *at++ = 0x40;
      *at++ = PKT3(0x15, 3);
      *at++ = 9;
      *at++ = 1;
      *at++ = 1;
      *at++ = 0x2045;
      at = set_pgm(at, shader_a);
      *at++ = PKT3(0x15, 3);
      *at++ = 11;
      *at++ = 1;
      *at++ = 1;
      *at++ = 0x2045;
      at = wait_equal(at, slot_b, 4);
      const uint32_t stream_count = (uint32_t)(at - stream);

      const uint64_t mem_va = UINT64_C(0x4054e70000);
      uint8_t *const region = mmap((void *)(uintptr_t)mem_va, 4096, PROT_READ | PROT_WRITE,
                                   MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE, -1, 0);
      CHECK(region == (uint8_t *)(uintptr_t)mem_va);
      for (unsigned i = 0; i < 4096; i++)
         region[i] = (uint8_t)(i * 7 + 3);
      mem_base = mem_va;
      mem_bytes = 4096;

      line_count = 0;
      env = (struct radv_ps5_stall_env){.line = collect, .extent = extent, .address32_hi = 2};
      radv_ps5_stall_dump(&env, stream, stream_count);
      CHECK(line_count == env.lines && env.lines <= RADV_PS5_STALL_MAX_LINES && !has("line cap reached"));
      CHECK(has("stall gap lo=") && has(" dispatches=3 ") && has("compute_shaders=2"));
      CHECK(has("stall gap cs #0 n=2 ") && has("stall gap cs #1 n=1 "));
      char want[400], hex[129];
      /* The first dispatch's pairs: memory behind the first two, 64 bytes a line, and nothing behind the third. */
      CHECK(count_prefix("radv/ps5: stall gap dispatch mem u0/u1 va=0x4054e70000 off=") == 4);
      hex_of(hex, region, 64);
      snprintf(want, sizeof(want), "radv/ps5: stall gap dispatch mem u0/u1 va=0x4054e70000 off=0x0 %s", hex);
      CHECK(count_prefix(want) == 1);
      hex_of(hex, region + 192, 64);
      snprintf(want, sizeof(want), "radv/ps5: stall gap dispatch mem u0/u1 va=0x4054e70000 off=0xc0 %s", hex);
      CHECK(count_prefix(want) == 1);
      CHECK(count_prefix("radv/ps5: stall gap dispatch mem u2/u3 va=0x4054e70f80 off=") == 2);
      hex_of(hex, region + 0xf80 + 64, 64);
      snprintf(want, sizeof(want), "radv/ps5: stall gap dispatch mem u2/u3 va=0x4054e70f80 off=0x40 %s", hex);
      CHECK(count_prefix(want) == 1);
      CHECK(count_prefix("radv/ps5: stall gap dispatch mem u4/u5") == 0 && has("stall gap dispatch va u4/u5=0x4054e70100 "));
      /* The next compute shader's first dispatch is labelled; its pair is outside winsys memory. */
      CHECK(count_prefix("radv/ps5: stall gap cs#1 dispatch first i=") == 1 &&
            has("stall gap cs#1 dispatch user mask=0x003f u0=0x54e80000 u1=0x00000040 u2=0x54e70f80 u3=0x00000040"));
      CHECK(has("stall gap cs#1 dispatch va u0/u1=0x4054e80000 "));
      CHECK(count_prefix("radv/ps5: stall gap cs#1 dispatch mem u0/u1 va=0x4054e80000 not in winsys memory") == 1);
      CHECK(count_prefix("radv/ps5: stall gap cs#0 ") == 0);
      /* The code of each compute shader: 2 KiB for the first, the 1 KiB that is left of the memory for the second. */
      CHECK(count_prefix("radv/ps5: stall gap cs #0 code va=") == 32 && count_prefix("radv/ps5: stall gap cs #1 code va=") == 16);
      hex_of(hex, known, 64);
      snprintf(want, sizeof(want), "radv/ps5: stall gap cs #0 code va=0x%llx off=0x0 %s", (unsigned long long)shader_a, hex);
      CHECK(count_prefix(want) == 1);
      hex_of(hex, known + 7168 + 960, 64);
      snprintf(want, sizeof(want), "radv/ps5: stall gap cs #1 code va=0x%llx off=0x3c0 %s", (unsigned long long)shader_b, hex);
      CHECK(count_prefix(want) == 1);

      /* A shader outside winsys memory says so, once. */
      uint32_t out_stream[64];
      at = out_stream;
      at = wait_equal(at, slot_a, 1);
      at = wait_equal(at, slot_a, 2);
      at = wait_equal(at, slot_b, 3);
      at = set_pgm(at, shader_out);
      *at++ = PKT3(0x15, 3);
      *at++ = 1;
      *at++ = 1;
      *at++ = 1;
      *at++ = 0x2045;
      at = wait_equal(at, slot_b, 4);
      line_count = 0;
      env = (struct radv_ps5_stall_env){.line = collect, .extent = extent, .address32_hi = 2};
      radv_ps5_stall_dump(&env, out_stream, (uint32_t)(at - out_stream));
      CHECK(count_prefix("radv/ps5: stall gap cs #0 code va=0x123400 not in winsys memory") == 1);

      /* More compute shaders than are shown: the first four get their dispatch and code, the rest only the count line. */
      uint32_t many[512];
      at = many;
      at = wait_equal(at, slot_a, 1);
      at = wait_equal(at, slot_a, 2);
      at = wait_equal(at, slot_b, 3);
      for (unsigned c = 0; c < 6; c++) {
         at = set_pgm(at, shader_a + 256 * c);
         *at++ = PKT3(0x76, 2);
         *at++ = RADV_PS5_STALL_CS_USER_REG;
         *at++ = 0x54e70000u;
         *at++ = 0x40;
         *at++ = PKT3(0x15, 3);
         *at++ = 1 + c;
         *at++ = 1;
         *at++ = 1;
         *at++ = 0x2045;
      }
      at = wait_equal(at, slot_b, 4);
      line_count = 0;
      env = (struct radv_ps5_stall_env){.line = collect, .extent = extent, .address32_hi = 2};
      radv_ps5_stall_dump(&env, many, (uint32_t)(at - many));
      CHECK(env.lines <= RADV_PS5_STALL_MAX_LINES && !has("line cap reached"));
      CHECK(has("compute_shaders=6") && has("stall gap cs #3 n=1 ") && !has("stall gap cs #4 "));
      CHECK(count_prefix("radv/ps5: stall gap cs#1 dispatch first") == 1 && count_prefix("radv/ps5: stall gap cs#3 dispatch first") == 1 &&
            count_prefix("radv/ps5: stall gap cs#4 ") == 0);
      CHECK(count_prefix("radv/ps5: stall gap cs #0 code va=") + count_prefix("radv/ps5: stall gap cs #1 code va=") +
               count_prefix("radv/ps5: stall gap cs #2 code va=") + count_prefix("radv/ps5: stall gap cs #3 code va=") ==
            32 + 32 + 32 + 32 - 0);
      CHECK(count_prefix("radv/ps5: stall gap cs #4 code") == 0);

      munmap(region, 4096);
      mem_bytes = 0;
      *slot_b = 0;
   }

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
