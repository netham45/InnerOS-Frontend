/* SPDX-License-Identifier: MIT */
/* Stands in for the console driver's ps5wl_radv_await (Mesa 0225), preloaded into gpud-host by tests/vtest-fence-await.py: writes a line for every call to the file
 * PS5WL_TEST_AWAIT_LOG. */
#include <stdio.h>
#include <stdlib.h>

__attribute__((visibility("default"))) void ps5wl_radv_await(void);

void ps5wl_radv_await(void)
{
    static FILE *log;       /* one thread asks: the fence thread */
    if (!log) log = fopen(getenv("PS5WL_TEST_AWAIT_LOG"), "w");
    if (!log) abort();
    fputs("asked\n", log);
    fflush(log);
}
