/* Native quota-policy test; no Vulkan or physical memory is allocated.
 * Build against the pinned renderer headers, with dead renderer entry points
 * discarded by --gc-sections. Run both profiles, without touching the PS5:
 * src=build/gpud/sources/virglrenderer-1.2.0/src
 * inc="-Igpu-server/include -Ibuild/gpud/host -I$src -I$src/venus"
 * cc -std=gnu11 -Wall -Wextra -Werror -pthread -ffunction-sections -fdata-sections $inc \
 *    gpu-server/tests/gpud-quota.c -Wl,--gc-sections -o ~/lkl-kernel/build/venus-quota-host && ~/lkl-kernel/build/venus-quota-host
 * cc -std=gnu11 -Wall -Wextra -Werror -pthread -DPS5WL_PS5 -ffunction-sections -fdata-sections $inc \
 *    -Icommon/ps5log gpu-server/tests/gpud-quota.c -Wl,--gc-sections -o ~/lkl-kernel/build/venus-quota-ps5-policy && ~/lkl-kernel/build/venus-quota-ps5-policy
 */
#include "../core/gpud.c"
#include <assert.h>

#ifdef PS5WL_PS5
/* Only quota-rejection diagnostics are retained by --gc-sections. */
void ps5log(const char *fmt, ...)
{
    (void)fmt;
}
#endif

#define MIB (UINT64_C(1024) * 1024)
static struct context first = {.id = 1}, second = {.id = 2};

static void empty(void)
{
    assert(first.host_bytes == 0 && first.device_bytes == 0 && first.allocations == 0);
    assert(second.host_bytes == 0 && second.device_bytes == 0 && second.allocations == 0);
    assert(gpud_core_memory_snapshot().host_charged == 0);
}

int main(void)
{
    const struct ps5wl_gpud_config defaults = {0};
    contexts = &first;
    first.next = &second;
    host_limit = gpud_host_limit(&defaults);
    device_limit = gpud_device_limit(&defaults);
#ifdef PS5WL_PS5
    assert(host_limit == 1024 * MIB && device_limit == 3072 * MIB);
    /* 128 independent 8 MiB HOST_VISIBLE reservations fill the admission
     * budget, including any SHM fallback, without pretending to allocate it. */
    for (unsigned i = 0; i < 128; ++i) assert(gpud_memory_reserve(1, true, 8 * MIB));
    assert(!gpud_memory_reserve(1, true, 8 * MIB));
    assert(gpud_core_memory_snapshot().host_charged == 1024 * MIB);
    for (unsigned i = 0; i < 128; ++i) gpud_memory_release(1, true, 8 * MIB);
#else
    assert(host_limit == 512 * MIB && device_limit == 1024 * MIB);
#endif
    /* Device-local RADV can consume more than 1 GiB after the 8 GiB donor;
     * this is not evidence of >1 GiB HOST_VISIBLE backing. */
#ifdef PS5WL_PS5
    for (unsigned i = 0; i < 160; ++i) assert(gpud_memory_reserve(1, false, 8 * MIB));
    assert(first.device_bytes == 1280 * MIB);
    for (unsigned i = 0; i < 160; ++i) gpud_memory_release(1, false, 8 * MIB);
#else
    for (unsigned i = 0; i < 128; ++i) assert(gpud_memory_reserve(1, false, 8 * MIB));
    assert(!gpud_memory_reserve(1, false, 8 * MIB));
    for (unsigned i = 0; i < 128; ++i) gpud_memory_release(1, false, 8 * MIB);
#endif
    empty();

    const struct ps5wl_gpud_config override = {
        .host_bytes_per_ctx = 16 * MIB, .device_bytes_per_ctx = 16 * MIB,
    };
    host_limit = gpud_host_limit(&override);
    device_limit = gpud_device_limit(&override);
    for (unsigned cls = 0; cls < 2; ++cls) {
        bool host = cls != 0;
        assert(gpud_memory_reserve(1, host, 8 * MIB));
        assert(gpud_memory_reserve(1, host, 8 * MIB));
        assert(!gpud_memory_reserve(1, host, 8 * MIB));
        gpud_memory_release(1, host, 8 * MIB);
        assert(gpud_memory_reserve(1, host, 8 * MIB));
        gpud_memory_release(1, host, 8 * MIB);
        gpud_memory_release(1, host, 8 * MIB);
    }
    empty();

    /* Arithmetic and aggregate metrics must not wrap even with an explicit
     * UINT64_MAX override across multiple contexts. */
    host_limit = device_limit = UINT64_MAX;
    assert(gpud_memory_reserve(1, true, UINT64_MAX - 8 * MIB));
    assert(gpud_memory_reserve(2, true, 8 * MIB));
    assert(!gpud_memory_reserve(2, true, 1));
    assert(gpud_core_memory_snapshot().host_charged == UINT64_MAX);
    gpud_memory_release(1, true, UINT64_MAX - 8 * MIB);
    gpud_memory_release(2, true, 8 * MIB);
    assert(gpud_memory_reserve(1, false, UINT64_MAX));
    assert(!gpud_memory_reserve(1, false, 1));
    gpud_memory_release(1, false, UINT64_MAX);
    empty();
    puts("gpud quota profiles, overrides, release, overflow: PASS");
    return 0;
}
