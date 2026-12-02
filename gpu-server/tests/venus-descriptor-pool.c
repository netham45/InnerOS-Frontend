#include <assert.h>
#include <stdio.h>
#include <stdlib.h>

#include "venus_metrics.h"
#include "vkr_descriptor_set.h"
#include "vkr_device.h"

static VkResult alloc_result, reset_result;
static uintptr_t next_native = 1000;
static const VkDevice native_device = (VkDevice)(uintptr_t)13;
static const VkDescriptorPool native_pool = (VkDescriptorPool)(uintptr_t)17;

static uint32_t hash_id(const void *key)
{
    return (uint32_t)*(const vkr_object_id *)key;
}

static bool eq_id(const void *a, const void *b)
{
    return *(const vkr_object_id *)a == *(const vkr_object_id *)b;
}

static VKAPI_ATTR VkResult VKAPI_CALL fake_alloc(VkDevice dev,
        const VkDescriptorSetAllocateInfo *info, VkDescriptorSet *sets)
{
    assert(dev == native_device && info->descriptorPool == native_pool);
    if (alloc_result == VK_SUCCESS)
        for (uint32_t i = 0; i < info->descriptorSetCount; i++)
            sets[i] = (VkDescriptorSet)next_native++;
    return alloc_result;
}

static VKAPI_ATTR VkResult VKAPI_CALL fake_reset(VkDevice dev, VkDescriptorPool pool,
                                                  VkDescriptorPoolResetFlags flags)
{
    assert(dev == native_device && pool == native_pool && !flags);
    return reset_result;
}

static VkResult allocate(struct vkr_context *ctx, struct vkr_device *dev,
                         struct vkr_descriptor_pool *pool, unsigned count,
                         VkDescriptorSet *ids)
{
    VkDescriptorSetAllocateInfo info = {
        .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO,
        .descriptorPool = (VkDescriptorPool)pool,
        .descriptorSetCount = count,
    };
    struct vn_command_vkAllocateDescriptorSets args = {
        .device = (VkDevice)dev, .pAllocateInfo = &info, .pDescriptorSets = ids,
    };
    ctx->dispatch.dispatch_vkAllocateDescriptorSets(&ctx->dispatch, &args);
    vkr_cs_decoder_reset_temp_pool(&ctx->decoder);
    return args.ret;
}

static VkResult reset(struct vkr_context *ctx, struct vkr_device *dev,
                      struct vkr_descriptor_pool *pool)
{
    struct vn_command_vkResetDescriptorPool args = {
        .device = (VkDevice)dev, .descriptorPool = (VkDescriptorPool)pool,
    };
    ctx->dispatch.dispatch_vkResetDescriptorPool(&ctx->dispatch, &args);
    return args.ret;
}

int main(void)
{
    struct vkr_context ctx = {0};
    ctx.object_table = _mesa_hash_table_create(NULL, hash_id, eq_id);
    assert(ctx.object_table && mtx_init(&ctx.object_mutex, mtx_plain) == thrd_success);
    assert(vkr_cs_decoder_init(&ctx.decoder, &ctx) == thrd_success);
    ctx.dispatch.data = &ctx;
    ctx.dispatch.decoder = (struct vn_cs_decoder *)&ctx.decoder;
    vkr_context_init_descriptor_pool_dispatch(&ctx);
    vkr_context_init_descriptor_set_dispatch(&ctx);

    struct vkr_device dev = { .base = { .type = VK_OBJECT_TYPE_DEVICE,
        .handle.device = native_device },
        .proc_table = { .AllocateDescriptorSets = fake_alloc, .ResetDescriptorPool = fake_reset } };
    struct vkr_descriptor_pool pool = { .base = { .type = VK_OBJECT_TYPE_DESCRIPTOR_POOL,
        .handle.descriptor_pool = native_pool }, .flags = VK_DESCRIPTOR_POOL_CREATE_FREE_DESCRIPTOR_SET_BIT };
    list_inithead(&pool.descriptor_sets);

    enum { SETS = VKR_DESCRIPTOR_SET_CACHE + 2 };
    VkDescriptorSet ids[SETS];
    for (unsigned i = 0; i < SETS; i++) ids[i] = (VkDescriptorSet)(uintptr_t)(i + 1);
    struct venus_metrics *metrics = calloc(1, sizeof(*metrics));
    assert(metrics);
    venus_ring_metrics = metrics;
    assert(allocate(&ctx, &dev, &pool, SETS, ids) == VK_SUCCESS);
    assert(!metrics->cost[VENUS_DESCRIPTOR_ALLOC_TOTAL].wall.count);
    for (unsigned i = 0; i < SETS; i++) {
        const struct vkr_descriptor_set *set = vkr_context_get_object(&ctx, i + 1);
        assert(ids[i] == (VkDescriptorSet)(uintptr_t)(i + 1));
        assert(set && set->pool == &pool && set->device == &dev);
        assert(set->base.handle.descriptor_set == (VkDescriptorSet)(uintptr_t)(i + 1000));
    }
    reset_result = VK_ERROR_OUT_OF_DEVICE_MEMORY;
    assert(reset(&ctx, &dev, &pool) == reset_result);
    assert(_mesa_hash_table_num_entries(ctx.object_table) == SETS);
    reset_result = VK_SUCCESS;
    metrics->sample_batch = true;
    assert(reset(&ctx, &dev, &pool) == VK_SUCCESS);
    assert(metrics->cost[VENUS_DESCRIPTOR_UNPUBLISH].wall.count == 1);
    assert(!_mesa_hash_table_num_entries(ctx.object_table));
    assert(pool.cached_count == VKR_DESCRIPTOR_SET_CACHE);

    struct vkr_descriptor_set *cached = pool.cached;
    alloc_result = VK_ERROR_OUT_OF_POOL_MEMORY;
    assert(allocate(&ctx, &dev, &pool, 1, ids) == alloc_result);
    assert(!ids[0] && pool.cached == cached && !_mesa_hash_table_num_entries(ctx.object_table));
    alloc_result = VK_SUCCESS;
    ids[0] = (VkDescriptorSet)(uintptr_t)31;
    assert(allocate(&ctx, &dev, &pool, 1, ids) == VK_SUCCESS);
    assert(vkr_context_get_object(&ctx, 31) == cached);
    assert(pool.cached_count == VKR_DESCRIPTOR_SET_CACHE - 1);

    ids[0] = ids[1] = (VkDescriptorSet)(uintptr_t)177;
    assert(allocate(&ctx, &dev, &pool, 2, ids) == VK_ERROR_OUT_OF_HOST_MEMORY);
    assert(ctx.cs_fatal_error && !ids[0] && !ids[1]);
    assert(!vkr_context_get_object(&ctx, 177));
    assert(vkr_context_get_object(&ctx, 31) == cached);
    assert(metrics->cost[VENUS_DESCRIPTOR_ALLOC_TOTAL].wall.count == 3);
    vkr_descriptor_pool_release(&ctx, &pool);
    assert(!pool.cached_count && !pool.cached && list_is_empty(&pool.descriptor_sets));
    assert(!_mesa_hash_table_num_entries(ctx.object_table));
    venus_ring_metrics = NULL;
    free(metrics);
    vkr_cs_decoder_fini(&ctx.decoder);
    mtx_destroy(&ctx.object_mutex);
    _mesa_hash_table_destroy(ctx.object_table, NULL);
    puts("venus-descriptor-pool: publication, reset/cache, null rollback and timing passed");
    return 0;
}
