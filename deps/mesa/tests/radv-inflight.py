#!/usr/bin/env python3
"""Patch 0068 host test: concurrent identical pipeline compiles run once.

Extracts radv_pipeline_inflight_{begin,end} and the entry struct from the
patched Mesa tree (run the full ordered Mesa prepare first) and drives them
with real threads: a second thread creating the same pipeline waits for the
owner and sees its result, different pipelines never wait, and a thread never
waits for an entry it owns itself. From the frontend root, on kvmhost:
    python3 deps/mesa/tests/radv-inflight.py --src build/mesa/sources/mesa-26.2.0
"""
import argparse
import re
import subprocess
import sys
import tempfile
from pathlib import Path

HARNESS = r'''
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <inttypes.h>
#include <time.h>
#include "c11/threads.h"
#include "util/list.h"

#define BLAKE3_KEY_LEN 32

%(struct)s

static int64_t
os_time_get_nano(void)
{
   struct timespec ts;
   clock_gettime(CLOCK_MONOTONIC, &ts);
   return (int64_t)ts.tv_sec * 1000000000 + ts.tv_nsec;
}

%(code)s

#define CHECK(cond) do { if (!(cond)) { fprintf(stderr, "FAIL %%s:%%d %%s\n", __FILE__, __LINE__, #cond); exit(1); } } while (0)

static void key_fill(uint8_t *key, uint8_t v) { memset(key, v, BLAKE3_KEY_LEN); }

/* Emulates the cache lookup done after a wait: the owner publishes before it ends. */
static atomic_int cached;
static atomic_int compiles;
static atomic_int waiters_seen;
static atomic_int fail_first;
static int dev1, dev2;

static int
create_pipeline(void *arg)
{
   uint8_t key[BLAKE3_KEY_LEN];
   key_fill(key, 7);
   struct radv_pipeline_inflight inflight = {0};
   (void)arg;
   if (!atomic_load(&cached)) {
      if (radv_pipeline_inflight_begin(&inflight, &dev1, key)) {
         atomic_fetch_add(&waiters_seen, 1);
         if (atomic_load(&cached)) {
            radv_pipeline_inflight_end(&inflight);
            return 0;
         }
      }
      atomic_fetch_add(&compiles, 1);
      usleep(30000);
      /* A failed compile publishes nothing but still wakes the waiters. */
      if (!atomic_exchange(&fail_first, 0))
         atomic_store(&cached, 1);
      radv_pipeline_inflight_end(&inflight);
   }
   return 0;
}

static atomic_int started, done;
struct wait_arg {
   const void *device;
   const uint8_t *key;
   int64_t waited_ns, age_ns;
   uint64_t on;
};

static int
waiter(void *arg)
{
   struct wait_arg *w = arg;
   struct radv_pipeline_inflight inflight = {0};
   atomic_store(&started, 1);
   bool waited = radv_pipeline_inflight_begin(&inflight, w->device, w->key);
   w->waited_ns = inflight.waited_ns;
   w->age_ns = inflight.waited_on_age_ns;
   w->on = inflight.waited_on;
   atomic_store(&done, waited ? 2 : 1);
   radv_pipeline_inflight_end(&inflight);
   return 0;
}

int
main(void)
{
   uint8_t k1[BLAKE3_KEY_LEN], k2[BLAKE3_KEY_LEN];
   key_fill(k1, 1);
   key_fill(k2, 2);

   /* Alone: no wait; the same thread may register the same key again. */
   struct radv_pipeline_inflight a = {0}, b = {0};
   CHECK(!radv_pipeline_inflight_begin(&a, &dev1, k1));
   CHECK(a.active);
   CHECK(!radv_pipeline_inflight_begin(&b, &dev1, k1));
   radv_pipeline_inflight_end(&b);
   radv_pipeline_inflight_end(&a);
   CHECK(!a.active && !b.active);

   /* Different keys, and the same key on another device, never wait. */
   CHECK(!radv_pipeline_inflight_begin(&a, &dev1, k1));
   thrd_t t;
   struct wait_arg other_key = {&dev1, k2}, other_device = {&dev2, k1}, same = {&dev1, k1};
   atomic_store(&started, 0);
   atomic_store(&done, 0);
   CHECK(thrd_create(&t, waiter, &other_key) == thrd_success);
   CHECK(thrd_join(t, NULL) == thrd_success);
   CHECK(atomic_load(&done) == 1);
   atomic_store(&done, 0);
   CHECK(thrd_create(&t, waiter, &other_device) == thrd_success);
   CHECK(thrd_join(t, NULL) == thrd_success);
   CHECK(atomic_load(&done) == 1);

   /* The same key and device waits until the owner ends, then reports the wait. */
   atomic_store(&started, 0);
   atomic_store(&done, 0);
   CHECK(thrd_create(&t, waiter, &same) == thrd_success);
   while (!atomic_load(&started))
      usleep(1000);
   usleep(100000);
   CHECK(atomic_load(&done) == 0);
   radv_pipeline_inflight_end(&a);
   CHECK(thrd_join(t, NULL) == thrd_success);
   CHECK(atomic_load(&done) == 2);
   CHECK(same.waited_ns >= 90000000 && same.waited_ns < 5000000000);
   CHECK(same.age_ns >= same.waited_ns && same.age_ns < 5000000000);
   CHECK(same.on == (uint64_t)(uintptr_t)thrd_current());
   struct radv_pipeline_inflight same_inflight = {.waited_ns = same.waited_ns, .waited_on_age_ns = same.age_ns, .waited_on = same.on};

   /* Many creators of one pipeline: exactly one compiles, the rest reuse it. */
   thrd_t ts[8];
   for (int i = 0; i < 8; i++)
      CHECK(thrd_create(&ts[i], create_pipeline, NULL) == thrd_success);
   for (int i = 0; i < 8; i++)
      CHECK(thrd_join(ts[i], NULL) == thrd_success);
   CHECK(atomic_load(&compiles) == 1);

   /* The owner fails without publishing: the waiters wake, one retries and the rest reuse it. */
   atomic_store(&cached, 0);
   atomic_store(&compiles, 0);
   atomic_store(&fail_first, 1);
   for (int i = 0; i < 8; i++)
      CHECK(thrd_create(&ts[i], create_pipeline, NULL) == thrd_success);
   for (int i = 0; i < 8; i++)
      CHECK(thrd_join(ts[i], NULL) == thrd_success);
   CHECK(atomic_load(&compiles) == 2);

   /* A create under the threshold says nothing; one over it names where its time went. */
   char line[512] = "";
   struct radv_pipeline_inflight none = {0};
   int saved = dup(2);
   FILE *cap = tmpfile();
   CHECK(saved >= 0 && cap);
   dup2(fileno(cap), 2);
   radv_pipeline_report_slow("graphics", 0x1234, os_time_get_nano() - 10000000, radv_pipeline_thread_cpu_ns(), &none, 0, 0, 0);
   radv_pipeline_report_slow("compute", 0xabcdef, os_time_get_nano() - 4001000000, radv_pipeline_thread_cpu_ns(), &same_inflight,
                             1000000, 2000000, -3);
   fflush(stderr);
   dup2(saved, 2);
   rewind(cap);
   CHECK(fgets(line, sizeof(line), cap));
   CHECK(strstr(line, "radv/ps5 slow pipeline: type=compute hash=0000000000abcdef wall_ms=40"));
   CHECK(strstr(line, " cpu_ms=0 wait_ms=") && strstr(line, " compile_ms=1 create_ms=2 result=-3"));
   CHECK(!fgets(line, sizeof(line), cap));
   fclose(cap);
   printf("ok compiles=%%d waited=%%d\n", atomic_load(&compiles), atomic_load(&waiters_seen));
   return 0;
}
'''


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--src', required=True, type=Path, help='prepared Mesa source tree')
    src = parser.parse_args().src.resolve()

    header = (src / 'src/amd/vulkan/radv_pipeline_cache.h').read_text()
    cfile = (src / 'src/amd/vulkan/radv_pipeline_cache.c').read_text()
    struct = re.search(r'struct radv_pipeline_inflight \{.*?\n\};\n', header, re.S)
    protos = re.search(r'bool radv_pipeline_inflight_begin\(.*?\);\n', header, re.S)
    slow = re.search(r'#define RADV_PS5_SLOW_PIPELINE_NS.*?int result\);\n', header, re.S)
    code = re.search(r'static once_flag radv_inflight_once.*?(?=\nvoid\nradv_hash_graphics_spirv_to_nir)', cfile, re.S)
    if not (struct and protos and slow and code):
        sys.exit('patch 0068 and 0123 are not applied to ' + str(src))
    text = HARNESS % {'struct': struct.group(0) + protos.group(0) + 'void radv_pipeline_inflight_end(struct radv_pipeline_inflight *inflight);\n' + slow.group(0),
                      'code': code.group(0)}
    with tempfile.TemporaryDirectory() as tmp:
        c = Path(tmp) / 'inflight.c'
        exe = Path(tmp) / 'inflight'
        c.write_text(text)
        subprocess.run(['gcc', '-std=gnu11', '-O1', '-g', '-Wall', '-Werror', '-pthread',
                        '-DHAVE_PTHREAD', '-DHAVE_THRD_CREATE', '-DHAVE_STRUCT_TIMESPEC',
                        '-I', str(src / 'src'), '-I', str(src / 'include'),
                        str(c), '-o', str(exe)],
                       check=True)
        subprocess.run([str(exe)], check=True, timeout=60)


if __name__ == '__main__':
    main()
