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

static mtx_t *wire_mutex;
static unsigned wire_calls;
static VKAPI_ATTR void VKAPI_CALL fake_wire_update(
    VkDevice dev, uint32_t writes, const VkWriteDescriptorSet *w,
    uint32_t copies, const VkCopyDescriptorSet *c)
{
    assert(dev == native_device && writes == 1 && copies == 1);
    assert(w->dstSet == (VkDescriptorSet)(uintptr_t)1000 && !w->pNext);
    assert(w->descriptorCount == 1 && w->descriptorType == VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER);
    assert(w->pBufferInfo->buffer == (VkBuffer)(uintptr_t)311);
    assert(w->pBufferInfo->offset == 16 && w->pBufferInfo->range == 64);
    assert(!c->pNext && c->srcSet == w->dstSet &&
           c->dstSet == (VkDescriptorSet)(uintptr_t)1001 && c->descriptorCount == 1);
    assert(mtx_trylock(wire_mutex) == thrd_success);
    mtx_unlock(wire_mutex);
    wire_calls++;
}

struct descriptor_wire {
    uint8_t bytes[192];
    size_t size;
};

static void put32(struct descriptor_wire *w, uint32_t v)
{
    assert(w->size + sizeof(v) <= sizeof(w->bytes));
    memcpy(w->bytes + w->size, &v, sizeof(v));
    w->size += sizeof(v);
}

static void put64(struct descriptor_wire *w, uint64_t v)
{
    assert(w->size + sizeof(v) <= sizeof(w->bytes));
    memcpy(w->bytes + w->size, &v, sizeof(v));
    w->size += sizeof(v);
}

static struct descriptor_wire descriptor_wire(uint64_t buffer_id)
{
    struct descriptor_wire w = {0};
    put32(&w, VK_COMMAND_TYPE_vkUpdateDescriptorSets_EXT);
    put32(&w, 0);
    put64(&w, 513); /* device ID */
    put32(&w, 1); put64(&w, 1); /* one VkWriteDescriptorSet */
    put32(&w, VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET); put64(&w, 0);
    put64(&w, 1); put32(&w, 0); put32(&w, 0);
    put32(&w, 1); put32(&w, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER);
    put64(&w, 0); /* no image infos */
    put64(&w, 1); put64(&w, buffer_id); put64(&w, 16); put64(&w, 64);
    put64(&w, 0); /* no buffer views */
    put32(&w, 1); put64(&w, 1); /* one VkCopyDescriptorSet */
    put32(&w, VK_STRUCTURE_TYPE_COPY_DESCRIPTOR_SET); put64(&w, 0);
    put64(&w, 1); put32(&w, 0); put32(&w, 0);
    put64(&w, 2); put32(&w, 0); put32(&w, 0); put32(&w, 1);
    return w;
}

static void test_descriptor_wire(struct vkr_context *ctx, struct vkr_device *dev)
{
    struct vkr_buffer buffer = {
        .base = { .id=514, .type=VK_OBJECT_TYPE_BUFFER, .handle.buffer=(VkBuffer)(uintptr_t)311 },
    };
    dev->base.id = 513;
    vkr_context_add_object(ctx, &dev->base);
    vkr_context_add_object(ctx, &buffer.base);
    dev->proc_table.UpdateDescriptorSets = fake_wire_update;
    wire_mutex = &ctx->object_mutex;
    const struct descriptor_wire valid = descriptor_wire(514);
    for (unsigned native = 0; native < 2; native++) {
        ctx->decoder.native_descriptor_updates = native;
        assert(vkr_context_submit_cmd(ctx, valid.bytes, valid.size));
        assert(wire_calls == native + 1 && !ctx->decoder.objects_locked &&
               !ctx->decoder.native_descriptors);
    }
    const struct descriptor_wire wrong_type = descriptor_wire(513);
    assert(!vkr_context_submit_cmd(ctx, wrong_type.bytes, wrong_type.size));
    assert(wire_calls == 2 && vkr_context_get_fatal(ctx));
    assert(mtx_trylock(wire_mutex) == thrd_success);
    mtx_unlock(wire_mutex);
    atomic_store(&ctx->cs_fatal_error, false);
    ctx->decoder.native_descriptor_updates = false;
    dev->proc_table.UpdateDescriptorSets = fake_update;
    assert(vkr_object_table_remove(&ctx->object_table, buffer.base.id, &buffer.base));
    assert(vkr_object_table_remove(&ctx->object_table, dev->base.id, &dev->base));
}

int main(void)
{
    struct vkr_context ctx = {0};
    assert(vkr_object_table_init(&ctx.object_table));
    assert(mtx_init(&ctx.object_mutex, mtx_plain) == thrd_success);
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
    test_descriptor_wire(&ctx, &dev);
    reset_result = VK_ERROR_OUT_OF_DEVICE_MEMORY;
    assert(reset(&ctx, &dev, &pool) == reset_result);
    assert(ctx.object_table.count == SETS);
    reset_result = VK_SUCCESS;
    metrics->sample_batch = true;
    assert(reset(&ctx, &dev, &pool) == VK_SUCCESS);
    assert(metrics->cost[VENUS_DESCRIPTOR_UNPUBLISH].wall.count == 1);
    assert(!ctx.object_table.count);
    assert(pool.cached_count == VKR_DESCRIPTOR_SET_CACHE);

    struct vkr_descriptor_set *cached = pool.cached;
    alloc_result = VK_ERROR_OUT_OF_POOL_MEMORY;
    assert(allocate(&ctx, &dev, &pool, 1, ids, VK_NULL_HANDLE) == alloc_result);
    assert(!ids[0] && pool.cached == cached && !ctx.object_table.count);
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
    assert(!ctx.object_table.count);
    venus_ring_metrics = NULL;
    atomic_store(&ctx.cs_fatal_error, false);
    test_descriptor_lanes(&ctx, &dev, &pool);
    vkr_descriptor_pool_release(&ctx, &pool);
    assert(!ctx.object_table.count);
    free(metrics);
    vkr_cs_decoder_fini(&ctx.decoder);
    mtx_destroy(&ctx.object_mutex);
    vkr_object_table_fini(&ctx.object_table, NULL);
    puts("venus-descriptor-pool: wire translation, rejection, publication, reset/cache and timing passed");
    return 0;
}
