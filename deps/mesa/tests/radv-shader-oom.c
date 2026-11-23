/* Host regression for patch 0018: when the shader's device memory is refused, radv_shader_create() must return NULL.
 * The real radv_pipeline_cache.c is compiled unchanged (radv-shader-oom.py gives it the PS5 build's include paths); everything it calls is
 * stubbed here. radv_shader_create_uncached() is the injected failure (no shader: a refused shader-arena BO, "GPU budget refused"); the
 * stub radv_parse_binary_debug_info() writes into the debug info like the real one, so the pre-fix code (which parsed through
 * &shader->dbg with shader == NULL) dies with a SEGV here exactly as R28 did on the console. Exit 0: NULL returned and nothing crashed. */
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

struct radv_device; struct vk_pipeline_cache; struct radv_shader; struct radv_shader_binary; struct radv_shader_debug_info;
struct radv_shader *radv_shader_create(struct radv_device *, struct vk_pipeline_cache *, const struct radv_shader_binary *, bool,
                                       struct radv_shader_debug_info *);

int radv_shader_create_uncached_calls;
int radv_shader_create_uncached(struct radv_device *d, const struct radv_shader_binary *b, bool r, void *rb, struct radv_shader_debug_info *dbg,
                                struct radv_shader **out)
{
    (void)d; (void)b; (void)r; (void)rb; (void)dbg;
    radv_shader_create_uncached_calls++;
    *out = NULL;
    return -3;      /* VK_ERROR_OUT_OF_DEVICE_MEMORY */
}
int radv_parse_binary_debug_info(const void *ci, const struct radv_shader_binary *b, struct radv_shader_debug_info *dbg)
{
    (void)ci; (void)b;
    ((struct { char pad[0x38]; void *p; } *)dbg)->p = calloc(1, 1);      /* the real function fills dbg->disasm_string etc. */
    return 0;
}
/* the rest of radv_pipeline_cache.c's undefined symbols: never reached by this test */
#define STUB0(name) void name(void) { abort(); }
STUB0(_mesa_blake3_compute) STUB0(_simple_mtx_plain_init_once) STUB0(blake3_hasher_finalize) STUB0(blake3_hasher_init)
STUB0(blake3_hasher_update) STUB0(blob_copy_bytes) STUB0(blob_finish_get_buffer) STUB0(blob_init) STUB0(blob_init_fixed)
STUB0(blob_read_bytes) STUB0(blob_read_string) STUB0(blob_read_uint32) STUB0(blob_reader_init) STUB0(blob_reserve_bytes)
STUB0(blob_skip_bytes) STUB0(blob_write_bytes) STUB0(blob_write_string) STUB0(blob_write_uint32) STUB0(mesa_mtx_lock)
STUB0(mesa_mtx_unlock) STUB0(nir_deserialize) STUB0(nir_serialize) STUB0(radv_create_pipeline_binary_from_rt_shader)
STUB0(radv_create_pipeline_binary_from_shader) STUB0(radv_free_shader_memory) STUB0(radv_shader_wait_for_upload) STUB0(ralloc_free)
STUB0(util_call_once_data_slow) STUB0(vk_pipeline_cache_add_nir) STUB0(vk_pipeline_cache_add_object)
STUB0(vk_pipeline_cache_create_and_insert_object) STUB0(vk_pipeline_cache_lookup_nir) STUB0(vk_pipeline_cache_lookup_object)
STUB0(vk_pipeline_cache_object_unref) STUB0(vk_raw_data_cache_object_create)
char vk_raw_data_cache_object_ops[64];

int main(void)
{
    /* the device is only used through &device->compiler_info: a large zeroed block stands in for it; skip_cache=true takes the uncached branch */
    void *device = calloc(1, 1u << 20);
    void *binary = calloc(1, 4096);
    struct radv_shader *shader = radv_shader_create(device, NULL, binary, true, NULL);
    if (shader) { printf("FAIL: a shader was returned although its memory was refused\n"); return 1; }
    if (radv_shader_create_uncached_calls != 1) { printf("FAIL: the failure was not injected (%d calls)\n", radv_shader_create_uncached_calls); return 1; }
    printf("RADV_SHADER_OOM PASS: radv_shader_create returned NULL on a refused shader allocation\n");
    return 0;
}
