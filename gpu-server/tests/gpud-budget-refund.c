/* PS5-profile accounting test of the Venus host-visible budget (no Vulkan, no memory is allocated).
 * R20 refused Geekbench's CREATE_BLOB (0x1201) because every host-visible allocation, direct-pool backed ones included,
 * was charged to the 409 MiB flexible window: effective Venus host-visible capacity 409 MiB instead of pool + window.
 * Pool-backed allocations now hand the window charge back (gpud_memory_budget_refund) while keeping the context quota.
 * src=build/gpud/sources/virglrenderer-1.2.0/src ; inc="-Igpu-server/include -Ibuild/gpud/host-virgl -I$src -I$src/venus"
 * cc -std=gnu11 -Wall -Wextra -Werror -pthread -DPS5WL_PS5 -ffunction-sections -fdata-sections $inc -Icommon/ps5log \
 *    gpu-server/tests/gpud-budget-refund.c gpu-server/core/gpu_budget.c -Wl,--gc-sections -o build/gpud/budget-refund && build/gpud/budget-refund */
#include "../core/gpud.c"
#include <assert.h>
#include <stdarg.h>
#include <stdio.h>

void ps5log(const char *fmt, ...) { (void)fmt; }

#define MIB (UINT64_C(1024) * 1024)
static struct context ctx_a = {.id = 1}, ctx_b = {.id = 2};

static uint64_t window_live(void)
{
    struct ps5wl_gpu_budget_snapshot s;
    ps5wl_gpu_budget_snapshot(&s);
    return s.live[PS5WL_GPU_BUDGET_VENUS_SHM];
}

int main(void)
{
    contexts = &ctx_a;
    ctx_a.next = &ctx_b;
    const struct ps5wl_gpud_config defaults = {0};
    host_limit = gpud_host_limit(&defaults);                 /* 1024 MiB per context on the console */
    device_limit = gpud_device_limit(&defaults);
    assert(host_limit == 1024 * MIB);
    assert(ps5wl_gpu_budget_configure(409 * MIB, 12 * 1024 * MIB, 512 * MIB) == 0);

    /* 1. pool-backed allocations: reserve, then the backing turns out to be the pool -> refund.  1000 MiB of them are
     * admitted although the flexible window is 409 MiB; the window never holds them. */
    for (unsigned i = 0; i < 125; ++i) {
        assert(gpud_memory_reserve(1, true, 8 * MIB));
        gpud_memory_budget_refund(1, 8 * MIB);
    }
    assert(ctx_a.host_bytes == 1000 * MIB && window_live() == 0 && ctx_a.budget_bytes == 0);
    assert(gpud_core_memory_snapshot().host_charged == 1000 * MIB);
    /* ... the per-context quota still bounds them */
    assert(gpud_memory_reserve(1, true, 24 * MIB) && ctx_a.host_bytes == 1024 * MIB);
    gpud_memory_budget_refund(1, 24 * MIB);
    assert(!gpud_memory_reserve(1, true, 1 * MIB) && window_live() == 0);   /* quota refusal leaves no window charge behind */
    /* freeing them (budget_charged = false) leaves the window alone and returns the quota */
    for (unsigned i = 0; i < 125; ++i) gpud_memory_free(1, 0, true, 8 * MIB, false);
    gpud_memory_free(1, 0, true, 24 * MIB, false);
    assert(ctx_a.host_bytes == 0 && window_live() == 0 && ctx_a.budget_bytes == 0);

    /* 2. SHM-backed allocations keep the window: 51 x 8 MiB = 408 MiB fit, the next is refused with nothing leaked */
    for (unsigned i = 0; i < 51; ++i) assert(gpud_memory_reserve(2, true, 8 * MIB));
    assert(window_live() == 408 * MIB && ctx_b.budget_bytes == 408 * MIB);
    assert(!gpud_memory_reserve(2, true, 8 * MIB));
    assert(window_live() == 408 * MIB && ctx_b.host_bytes == 408 * MIB && ctx_b.budget_bytes == 408 * MIB);

    /* 3. pool-backed allocations coexist with a full window */
    assert(!gpud_memory_reserve(1, true, 8 * MIB));          /* the window is full: a reserve is refused ... */
    for (unsigned i = 0; i < 50; ++i) gpud_memory_free(2, 0, true, 8 * MIB, true);
    assert(window_live() == 8 * MIB);
    /* 4. a resource that took over an SHM allocation's charge releases the window when it goes (unref path) */
    ctx_b.resources = NULL;
    gpud_memory_release_ex(2, true, 8 * MIB, true);
    assert(window_live() == 0 && ctx_b.host_bytes == 0 && ctx_b.budget_bytes == 0);
    /* a refund of more than the context holds is ignored, never a negative */
    gpud_memory_budget_refund(2, 1 * MIB);
    assert(window_live() == 0 && ctx_b.budget_bytes == 0);
    puts("GPUD BUDGET REFUND PASS");
    return 0;
}
