#include <assert.h>
#include <stdio.h>
#include <stdlib.h>

#include "venus_metrics.h"
#include "vkr_buffer.h"
#include "vkr_descriptor_set.h"
#include "vkr_device.h"
#include "vkr_lanes.h"
#include "vkr_ring.h"

static VkResult alloc_result, reset_result;
static atomic_uintptr_t next_native = 1000;
static const VkDevice native_device = (VkDevice)(uintptr_t)13;
static const VkDescriptorPool native_pool = (VkDescriptorPool)(uintptr_t)17;
static const VkDescriptorPool other_native_pool = (VkDescriptorPool)(uintptr_t)19;
static bool refuse_other;
static atomic_uint updates;
static VkDescriptorSet expected[2];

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
    assert(dev == native_device);
    assert(info->descriptorPool == native_pool || info->descriptorPool == other_native_pool);
    if (info->pSetLayouts) assert(info->pSetLayouts[0] == (VkDescriptorSetLayout)(uintptr_t)211);
    if (info->descriptorPool == other_native_pool && refuse_other) return VK_ERROR_OUT_OF_POOL_MEMORY;
    if (alloc_result == VK_SUCCESS)
        for (uint32_t i = 0; i < info->descriptorSetCount; i++)
            sets[i] = (VkDescriptorSet)atomic_fetch_add(&next_native, 1);
    return alloc_result;
}

static VKAPI_ATTR VkResult VKAPI_CALL fake_reset(VkDevice dev, VkDescriptorPool pool,
                                                  VkDescriptorPoolResetFlags flags)
{
    assert(dev == native_device && pool == native_pool && !flags);
    return reset_result;
}

static VKAPI_ATTR void VKAPI_CALL fake_update(VkDevice dev, uint32_t writes,
        const VkWriteDescriptorSet *w, uint32_t copies, const VkCopyDescriptorSet *c)
{
    assert(dev == native_device);
    if (writes) {
        assert(writes == 1 && !copies && !w->pNext && w->descriptorCount == 1);
        assert(w->descriptorType == VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER);
        assert(w->pBufferInfo->buffer == (VkBuffer)(uintptr_t)311);
        unsigned index = w->dstSet == expected[1];
        assert(w->dstSet == expected[index] && w->pBufferInfo->range == 100 + index);
        const unsigned bit = 1u << index;
        assert(!(atomic_fetch_or(&updates, bit) & bit));
    } else {
        assert(copies == 1 && c->srcSet == expected[0] && c->dstSet == expected[1]);
        assert(c->descriptorCount == 1 && atomic_load(&updates) == 3);
        atomic_fetch_or(&updates, 4);
    }
}

static VkResult allocate(struct vkr_context *ctx, struct vkr_device *dev,
                         struct vkr_descriptor_pool *pool, unsigned count,
                         VkDescriptorSet *ids, VkDescriptorSetLayout layout)
{
    VkDescriptorSetAllocateInfo info = {
        .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO,
        .descriptorPool = (VkDescriptorPool)pool,
        .descriptorSetCount = count,
        .pSetLayouts = layout ? &layout : NULL,
    };
    struct vn_command_vkAllocateDescriptorSets args = {
        .device = (VkDevice)dev, .pAllocateInfo = &info, .pDescriptorSets = ids,
    };
    struct vn_dispatch_context *dispatch = vkr_lane_current ? &vkr_lane_current->ring->dispatch : &ctx->dispatch;
    dispatch->dispatch_vkAllocateDescriptorSets(dispatch, &args);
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

static void test_descriptor_lanes(struct vkr_context *ctx, struct vkr_device *dev,
                                 struct vkr_descriptor_pool *pool)
{
    struct vkr_ring ring = { .dispatch = ctx->dispatch, .started = true };
    struct vkr_lane_ring lanes = { .queue = venus_lanes_create(true, &ring.started),
                                   .ctx = ctx, .ring = &ring, .collect = true };
    assert(lanes.queue);
    vkr_lane_current = &lanes;
    struct vkr_descriptor_pool other = {
        .base = { .type = VK_OBJECT_TYPE_DESCRIPTOR_POOL, .handle.descriptor_pool = other_native_pool },
        .flags = VK_DESCRIPTOR_POOL_CREATE_FREE_DESCRIPTOR_SET_BIT,
    };
    list_inithead(&other.descriptor_sets);
    struct vkr_descriptor_set_layout layout = {
        .base = { .type = VK_OBJECT_TYPE_DESCRIPTOR_SET_LAYOUT,
                  .handle.descriptor_set_layout = (VkDescriptorSetLayout)(uintptr_t)211 },
    };
    VkDescriptorSet first = (VkDescriptorSet)(uintptr_t)41, second = (VkDescriptorSet)(uintptr_t)42;
    refuse_other = true;
    assert(allocate(ctx, dev, pool, 1, &first, (VkDescriptorSetLayout)&layout) == VK_SUCCESS);
    assert(allocate(ctx, dev, &other, 1, &second, (VkDescriptorSetLayout)&layout) == VK_SUCCESS);
    assert(venus_lanes_changing_ids(lanes.queue));
    assert(!vkr_context_get_object(ctx, 41) && !vkr_context_get_object(ctx, 42));
    vkr_lanes_flush(&lanes);
    struct vkr_descriptor_set *a = vkr_context_get_object(ctx, 41);
    assert(a && a->pool == pool && !vkr_context_get_object(ctx, 42));
    refuse_other = false;
    assert(allocate(ctx, dev, &other, 1, &second, (VkDescriptorSetLayout)&layout) == VK_SUCCESS);
    vkr_lanes_flush(&lanes);
    struct vkr_descriptor_set *b = vkr_context_get_object(ctx, 42);
    assert(b && b->pool == &other);
    expected[0] = a->base.handle.descriptor_set;
    expected[1] = b->base.handle.descriptor_set;

    struct vkr_buffer buffer = {
        .base = { .type = VK_OBJECT_TYPE_BUFFER, .handle.buffer = (VkBuffer)(uintptr_t)311 },
    };
    struct vkr_descriptor_set *sets[] = {a, b};
    for (unsigned i = 0; i < 2; i++) {
        VkDescriptorBufferInfo info = { .buffer = (VkBuffer)&buffer, .range = 100 + i };
        VkWriteDescriptorSet write = {
            .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = (VkDescriptorSet)sets[i],
            .descriptorCount = 1, .descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, .pBufferInfo = &info,
        };
        struct vn_command_vkUpdateDescriptorSets args = {
            .device = (VkDevice)dev, .descriptorWriteCount = 1, .pDescriptorWrites = &write,
        };
        ring.dispatch.dispatch_vkUpdateDescriptorSets(&ring.dispatch, &args);
        assert(!atomic_load(&updates));
        *(volatile VkDeviceSize *)&info.range = 0;
        *(volatile VkDescriptorSet *)&write.dstSet = VK_NULL_HANDLE;
    }
    VkCopyDescriptorSet copy = {
        .sType = VK_STRUCTURE_TYPE_COPY_DESCRIPTOR_SET, .srcSet = (VkDescriptorSet)a,
        .dstSet = (VkDescriptorSet)b, .descriptorCount = 1,
    };
    struct vn_command_vkUpdateDescriptorSets args = {
        .device = (VkDevice)dev, .descriptorCopyCount = 1, .pDescriptorCopies = &copy,
    };
    ring.dispatch.dispatch_vkUpdateDescriptorSets(&ring.dispatch, &args);
    assert(atomic_load(&updates) == 7 && !venus_lanes_pending(lanes.queue));
    const struct venus_lane_stats stats = venus_lanes_collect(lanes.queue);
    assert(stats.waves == 3 && stats.wide == 2 && stats.wide_jobs == 4);
    vkr_lane_current = NULL;
    venus_lanes_destroy(lanes.queue);
    vkr_descriptor_pool_release(ctx, &other);
    assert(!vkr_context_get_object(ctx, 42));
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
        .proc_table = { .AllocateDescriptorSets = fake_alloc, .ResetDescriptorPool = fake_reset,
                        .UpdateDescriptorSets = fake_update } };
    struct vkr_descriptor_pool pool = { .base = { .type = VK_OBJECT_TYPE_DESCRIPTOR_POOL,
        .handle.descriptor_pool = native_pool }, .flags = VK_DESCRIPTOR_POOL_CREATE_FREE_DESCRIPTOR_SET_BIT };
    list_inithead(&pool.descriptor_sets);

    enum { SETS = VKR_DESCRIPTOR_SET_CACHE + 2 };
    VkDescriptorSet ids[SETS];
    for (unsigned i = 0; i < SETS; i++) ids[i] = (VkDescriptorSet)(uintptr_t)(i + 1);
    struct venus_metrics *metrics = calloc(1, sizeof(*metrics));
    assert(metrics);
    venus_ring_metrics = metrics;
    assert(allocate(&ctx, &dev, &pool, SETS, ids, VK_NULL_HANDLE) == VK_SUCCESS);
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
    assert(allocate(&ctx, &dev, &pool, 1, ids, VK_NULL_HANDLE) == alloc_result);
    assert(!ids[0] && pool.cached == cached && !_mesa_hash_table_num_entries(ctx.object_table));
    alloc_result = VK_SUCCESS;
    ids[0] = (VkDescriptorSet)(uintptr_t)31;
    assert(allocate(&ctx, &dev, &pool, 1, ids, VK_NULL_HANDLE) == VK_SUCCESS);
    assert(vkr_context_get_object(&ctx, 31) == cached);
    assert(pool.cached_count == VKR_DESCRIPTOR_SET_CACHE - 1);

    ids[0] = ids[1] = (VkDescriptorSet)(uintptr_t)177;
    assert(allocate(&ctx, &dev, &pool, 2, ids, VK_NULL_HANDLE) == VK_ERROR_OUT_OF_HOST_MEMORY);
    assert(ctx.cs_fatal_error && !ids[0] && !ids[1]);
    assert(!vkr_context_get_object(&ctx, 177));
    assert(vkr_context_get_object(&ctx, 31) == cached);
    assert(metrics->cost[VENUS_DESCRIPTOR_ALLOC_TOTAL].wall.count == 3);
    vkr_descriptor_pool_release(&ctx, &pool);
    assert(!pool.cached_count && !pool.cached && list_is_empty(&pool.descriptor_sets));
    assert(!_mesa_hash_table_num_entries(ctx.object_table));
    venus_ring_metrics = NULL;
    atomic_store(&ctx.cs_fatal_error, false);
    test_descriptor_lanes(&ctx, &dev, &pool);
    vkr_descriptor_pool_release(&ctx, &pool);
    assert(!_mesa_hash_table_num_entries(ctx.object_table));
    free(metrics);
    vkr_cs_decoder_fini(&ctx.decoder);
    mtx_destroy(&ctx.object_mutex);
    _mesa_hash_table_destroy(ctx.object_table, NULL);
    puts("venus-descriptor-pool: publication, reset/cache, null rollback and timing passed");
    return 0;
}
