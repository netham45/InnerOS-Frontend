/* P-MEM host harness: the executable-side exports the RADV PS5 winsys looks up with dlsym (the console's compositor exports them with
 * -Wl,--export-dynamic-symbol; the host gpud-host-inplace does not).  LD_PRELOAD into the server.
 *   ps5wl_gpu_budget_reserve / _release   admission: always granted here (the real policy is tested in tests/ps5-gpu-budget.c)
 *   ps5wl_venus_gpu_granted               NO pool: 0 unless PMEM_SHIM_GRANTED=1 (the harness's stand-in for a granted Venus pool chunk) */
#include <stdint.h>
#include <stdlib.h>

int ps5wl_gpu_budget_reserve(unsigned kind, uint64_t bytes)
{
    (void)kind;
    (void)bytes;
    return 0;
}

void ps5wl_gpu_budget_release(unsigned kind, uint64_t bytes)
{
    (void)kind;
    (void)bytes;
}

int ps5wl_venus_gpu_granted(const void *address, size_t length)
{
    (void)address;
    (void)length;
    const char *on = getenv("PMEM_SHIM_GRANTED");
    return on && *on == '1';
}
