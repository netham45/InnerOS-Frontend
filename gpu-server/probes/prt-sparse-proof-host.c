/* SPDX-License-Identifier: MIT
 * Host-only test of the standalone proof's verdict against the PS5 RADV
 * model. The default process must never opt in; the diagnostic and fault
 * cases run in separate exec'd children before driver initialization.
 */
#define VK_NO_PROTOTYPES
#include <vulkan/vulkan.h>
#include "prt-sparse-proof-check.h"
#include "radv_ps5_platform.h"
#include <dlfcn.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <unistd.h>

#define CHECK(c) do { if (!(c)) { fprintf(stderr, "PRT host proof failed at %d: %s\n", __LINE__, #c); return 1; } } while (0)
struct model {
    bool (*enabled)(void);
    uint64_t (*amm_calls)(void);
    void (*set_fault)(uint32_t);
    bool (*reserve)(uint64_t, bool, bool, uint64_t, struct radv_ps5_memory *);
    void (*release)(struct radv_ps5_memory *);
    bool (*alloc)(uint64_t, uint64_t, bool, struct radv_ps5_memory *);
    void (*free_memory)(struct radv_ps5_memory *);
    bool (*bind)(void *, uint64_t, const struct radv_ps5_memory *, uint64_t);
    bool (*unbind)(void *, uint64_t);
    bool (*read)(const void *, uint32_t *, bool *);
    bool (*write)(void *, uint32_t);
};

static bool
model_read(struct model *m, const void *at, uint32_t *value, uint32_t *code, uint32_t *resident)
{
    bool mapped;
    if (!m->read(at, value, &mapped)) return false;
    *resident = mapped;
    *code = mapped ? 0 : 1;
    return true;
}

static bool
model_proof(struct model *m, unsigned mutant)
{
    struct radv_ps5_memory range = {0}, backing = {0};
    struct ps5_prt_observation v;
    memset(&v, 0xff, sizeof(v));
    bool ran = false, unbound_after_unbind = false;
    if (!m->reserve(RADV_PS5_LARGE_BYTES, false, false, 0, &range) ||
        !m->alloc(RADV_PS5_PAGE_BYTES, RADV_PS5_PAGE_BYTES, false, &backing))
        goto done;
    void *bound = range.cpu + RADV_PS5_PAGE_BYTES;
    *(uint32_t *)backing.cpu = UINT32_C(0x8137ab51);
    if (!model_read(m, range.cpu, &v.unbound_value, &v.unbound_code, &v.unbound_resident)) goto done;
    if (mutant == 1) v.unbound_value = 1;
    if (mutant == 3) v.unbound_resident ^= 1;
    if (mutant == 2) {
        if (mprotect(range.cpu, RADV_PS5_PAGE_BYTES, PROT_READ | PROT_WRITE)) goto done;
        *(uint32_t *)range.cpu = UINT32_C(0xd15ca42);
        if (mprotect(range.cpu, RADV_PS5_PAGE_BYTES, PROT_READ)) goto done;
    } else if (!m->write(range.cpu, UINT32_C(0xd15ca42))) goto done;
    if (!model_read(m, range.cpu, &v.after_store_value, &v.after_store_code,
                    &v.after_store_resident)) goto done;
    if (mutant != 4 && !m->bind(bound, RADV_PS5_PAGE_BYTES, &backing, 0)) goto done;
    if (!model_read(m, bound, &v.bound_value, &v.bound_code, &v.bound_resident)) goto done;
    if (!m->write(bound, UINT32_C(0x59173ad2))) goto done;
    if (!model_read(m, bound, &v.bound_roundtrip_value,
                    &v.bound_roundtrip_code, &v.bound_roundtrip_resident)) goto done;
    if (mutant != 4 && *(uint32_t *)backing.cpu != UINT32_C(0x59173ad2)) goto done;
    if (mutant != 5 && mutant != 4 && !m->unbind(bound, RADV_PS5_PAGE_BYTES)) goto done;
    uint32_t value, code, resident;
    if (!model_read(m, bound, &value, &code, &resident)) goto done;
    unbound_after_unbind = !value && !resident;
    ran = true;
 done:
    if (range.cpu) m->release(&range);
    m->free_memory(&backing);
    const bool passed = ps5_prt_proof_pass(ran, &v) && unbound_after_unbind;
    return passed;
}

int
main(int argc, char **argv)
{
    CHECK(argc == 2 || (argc == 3 &&
          (!strcmp(argv[2], "--probe") || !strcmp(argv[2], "--no-amm") ||
           !strcmp(argv[2], "--init-fail"))));
    const bool diagnostic = argc == 3 && !strcmp(argv[2], "--probe");
    const uint32_t fault = argc == 3 ?
        (!strcmp(argv[2], "--no-amm") ? 1 : !strcmp(argv[2], "--init-fail") ? 2 : 0) : 0;
    void *lib = dlopen(argv[1], RTLD_NOW | RTLD_LOCAL);
    CHECK(lib);
#define SYM(name) dlsym(lib, #name)
    struct model m = {
        .enabled = SYM(radv_ps5_prt_enable_for_proof),
        .amm_calls = SYM(ps5wl_host_prt_amm_calls),
        .set_fault = SYM(ps5wl_host_prt_set_fault),
        .reserve = SYM(radv_ps5_vrange_reserve), .release = SYM(radv_ps5_vrange_release),
        .alloc = SYM(radv_ps5_memory_alloc), .free_memory = SYM(radv_ps5_memory_free),
        .bind = SYM(radv_ps5_vrange_bind), .unbind = SYM(radv_ps5_vrange_unbind),
        .read = SYM(radv_ps5_host_prt_read), .write = SYM(radv_ps5_host_prt_write),
    };
    PFN_vkGetInstanceProcAddr get = SYM(vk_icdGetInstanceProcAddr);
    CHECK(get && m.enabled && m.amm_calls && m.set_fault && m.reserve && m.release &&
          m.alloc && m.free_memory && m.bind && m.unbind && m.read && m.write);
    CHECK(m.amm_calls() == 0);
    if (fault) m.set_fault(fault);
    if (diagnostic) CHECK(m.enabled());
    else if (fault) CHECK(!m.enabled());
    PFN_vkCreateInstance create = (void *)get(VK_NULL_HANDLE, "vkCreateInstance");
    CHECK(create);
    const VkApplicationInfo app = {.sType = VK_STRUCTURE_TYPE_APPLICATION_INFO,
        .apiVersion = VK_API_VERSION_1_1};
    const VkInstanceCreateInfo ci = {.sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO,
        .pApplicationInfo = &app};
    VkInstance instance = VK_NULL_HANDLE;
    CHECK(create(&ci, NULL, &instance) == VK_SUCCESS);
    PFN_vkEnumeratePhysicalDevices enumerate = (void *)get(instance, "vkEnumeratePhysicalDevices");
    PFN_vkGetPhysicalDeviceFeatures features = (void *)get(instance, "vkGetPhysicalDeviceFeatures");
    PFN_vkGetPhysicalDeviceProperties properties = (void *)get(instance, "vkGetPhysicalDeviceProperties");
    PFN_vkDestroyInstance destroy = (void *)get(instance, "vkDestroyInstance");
    CHECK(enumerate && features && properties && destroy);
    VkPhysicalDevice physical = VK_NULL_HANDLE;
    uint32_t count = 1;
    CHECK(enumerate(instance, &count, &physical) == VK_SUCCESS && count && physical);
    VkPhysicalDeviceFeatures advertised;
    VkPhysicalDeviceProperties props;
    features(physical, &advertised);
    properties(physical, &props);
    CHECK(!!advertised.shaderResourceResidency == diagnostic);
    CHECK(!!props.sparseProperties.residencyNonResidentStrict == diagnostic);
    if (diagnostic) {
        for (unsigned mutant = 0; mutant <= 5; ++mutant) {
            fprintf(stderr, "host PRT proof mutant %u\n", mutant);
            CHECK(model_proof(&m, mutant) == (mutant == 0));
        }
        CHECK(m.amm_calls() > 0);
    } else {
        if (!fault) {
            struct radv_ps5_memory range = {0};
            CHECK(m.reserve(RADV_PS5_LARGE_BYTES, false, false, 0, &range));
            m.release(&range);
            CHECK(m.amm_calls() == 0);
            CHECK(!m.enabled()); /* a late attempt may not change a live session */
        }
        CHECK(m.amm_calls() == 0);
    }
    destroy(instance, NULL);
    dlclose(lib);
    if (argc == 2) {
        const char *cases[] = {"--probe", "--no-amm", "--init-fail"};
        for (unsigned i = 0; i < 3; ++i) {
            pid_t child = fork();
            CHECK(child >= 0);
            if (child == 0) {
                execl(argv[0], argv[0], argv[1], cases[i], (char *)NULL);
                _exit(127);
            }
            int status = 0;
            CHECK(waitpid(child, &status, 0) == child &&
                  WIFEXITED(status) && WEXITSTATUS(status) == 0);
        }
    }
    puts(diagnostic ? "host diagnostic model: pass; five mutants rejected" :
         fault ? "host AMM failure: residency features off; no AMM calls" :
                 "host production default: features off, no AMM calls; diagnostic and failures passed");
    return 0;
}
