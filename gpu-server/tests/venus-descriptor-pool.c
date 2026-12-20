#include <assert.h>
#include <stdio.h>
#include <stdlib.h>

#include "venus_metrics.h"
#include "vkr_buffer.h"
#include "vkr_command_buffer.h"
#include "vkr_descriptor_set.h"
#include "vkr_device.h"
#include "vkr_lanes.h"
#include "vkr_pipeline.h"
#include "vkr_ring.h"

static VkResult alloc_result, reset_result;
static VkResult free_result;
static unsigned free_calls, bind_calls;
static atomic_uintptr_t next_native = 1000;
static const VkDevice native_device = (VkDevice)(uintptr_t)13;
static const VkDescriptorPool native_pool = (VkDescriptorPool)(uintptr_t)17;
static const VkDescriptorPool other_native_pool = (VkDescriptorPool)(uintptr_t)19;
static bool refuse_other;
static atomic_uint updates;
static VkDescriptorSet expected[2];
static VkBuffer wire_buffer = (VkBuffer)(uintptr_t)311;
static VkDescriptorSet pending_expected;
static unsigned pending_calls;
static unsigned pending_draw_calls;

static VKAPI_ATTR void VKAPI_CALL fake_pending_draw(VkCommandBuffer buffer,
    uint32_t vertices, uint32_t instances, uint32_t first, uint32_t base)
{
    assert(buffer == (VkCommandBuffer)(uintptr_t)59 &&
           vertices == 3 && instances == 1 && !first && !base);
    pending_draw_calls++;
}

static VKAPI_ATTR void VKAPI_CALL fake_pending_bind(VkCommandBuffer buffer,
    VkPipelineBindPoint point, VkPipelineLayout layout, uint32_t first, uint32_t count,
    const VkDescriptorSet *sets, uint32_t dynamics, const uint32_t *offsets)
{
    (void)offsets;
    assert(buffer == (VkCommandBuffer)(uintptr_t)59 &&
           point == VK_PIPELINE_BIND_POINT_GRAPHICS &&
           layout == (VkPipelineLayout)(uintptr_t)79 &&
           !first && count == 1 && sets[0] == pending_expected &&
           !dynamics);
    pending_calls++;
}

static VKAPI_ATTR VkResult VKAPI_CALL fake_free(VkDevice dev, VkDescriptorPool pool,
                                               uint32_t count, const VkDescriptorSet *sets)
{
    assert(dev == native_device && pool == native_pool && count == 3);
    assert(sets[0] && !sets[1] && sets[2] && sets[0] != sets[2]);
    free_calls++;
    return free_result;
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

static void test_pending_allocation(struct vkr_context *ctx, struct vkr_device *dev)
{
    struct vkr_descriptor_pool pool = { .base = {
        .id = 901, .type = VK_OBJECT_TYPE_DESCRIPTOR_POOL, .handle.descriptor_pool = native_pool,
    }, .flags = VK_DESCRIPTOR_POOL_CREATE_FREE_DESCRIPTOR_SET_BIT };
    struct vkr_descriptor_set_layout set_layout = { .base = {
        .id = 902, .type = VK_OBJECT_TYPE_DESCRIPTOR_SET_LAYOUT,
        .handle.descriptor_set_layout = (VkDescriptorSetLayout)(uintptr_t)211,
    } };
    struct vkr_command_pool command_pool = { .base = {
        .id = 903, .type = VK_OBJECT_TYPE_COMMAND_POOL,
    } };
    struct vkr_command_buffer cmd = { .base = {
        .id = 904, .type = VK_OBJECT_TYPE_COMMAND_BUFFER,
        .handle.command_buffer = (VkCommandBuffer)(uintptr_t)59,
    }, .pool = &command_pool, .device = dev };
    struct vkr_pipeline_layout layout = { .base = {
        .id = 905, .type = VK_OBJECT_TYPE_PIPELINE_LAYOUT,
        .handle.pipeline_layout = (VkPipelineLayout)(uintptr_t)79,
    } };
    struct vkr_ring ring = { .dispatch = ctx->dispatch, .started = true };
    struct vkr_lane_ring lanes = { .queue = venus_lanes_create(true, &ring.started),
                                   .ctx = ctx, .ring = &ring, .collect = true };
    assert(lanes.queue);
    vkr_lane_current = &lanes;
    dev->proc_table.CmdBindDescriptorSets = fake_pending_bind;
    dev->proc_table.CmdDraw = fake_pending_draw;
    for (unsigned fail = 0; fail < 2; fail++) {
        VkDescriptorSet id = (VkDescriptorSet)(uintptr_t)(910 + fail);
        pending_expected = (VkDescriptorSet)atomic_load(&next_native);
        alloc_result = fail ? VK_ERROR_OUT_OF_POOL_MEMORY : VK_SUCCESS;
        assert(allocate(ctx, dev, &pool, 1, &id,
                        (VkDescriptorSetLayout)&set_layout) == VK_SUCCESS);
        /* The decoder hands a pending ID to the bind tagged. */
        VkDescriptorSet named = (VkDescriptorSet)((uintptr_t)id | VKR_PENDING_SET_TAG);
        struct vn_command_vkCmdBindDescriptorSets bind = {
            .commandBuffer = (VkCommandBuffer)&cmd,
            .pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS,
            .layout = (VkPipelineLayout)&layout,
            .descriptorSetCount = 1,
            .pDescriptorSets = &named,
        };
        ring.dispatch.dispatch_vkCmdBindDescriptorSets(&ring.dispatch, &bind);
        struct vn_command_vkCmdDraw draw = {
            .commandBuffer = (VkCommandBuffer)&cmd,
            .vertexCount = 3, .instanceCount = 1,
        };
        ring.dispatch.dispatch_vkCmdDraw(&ring.dispatch, &draw);
        assert(venus_lanes_pending(lanes.queue) &&
               pending_calls == fail && pending_draw_calls == fail);
        vkr_lanes_flush(&lanes);
        assert(pending_calls == 1 && pending_draw_calls == 1);
        if (fail) {
            assert(vkr_context_get_fatal(ctx));
            assert(!vkr_context_get_object(ctx, 911));
            atomic_store(&ctx->cs_fatal_error, false);
        } else {
            assert(vkr_context_get_object(ctx, 910));
            vkr_descriptor_pool_release(ctx, &pool);
        }
    }
    vkr_descriptor_pool_release(ctx, &pool);
    vkr_lane_current = NULL;
    venus_lanes_destroy(lanes.queue);
    alloc_result = VK_SUCCESS;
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
        .base = { .id = 82, .type = VK_OBJECT_TYPE_DESCRIPTOR_POOL, .handle.descriptor_pool = other_native_pool },
        .flags = VK_DESCRIPTOR_POOL_CREATE_FREE_DESCRIPTOR_SET_BIT,
    };
    struct vkr_descriptor_set_layout layout = {
        .base = { .id = 83, .type = VK_OBJECT_TYPE_DESCRIPTOR_SET_LAYOUT,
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
    assert(vkr_context_get_fatal(ctx));
    atomic_store(&ctx->cs_fatal_error, false); /* independent fixture after failed ring */
    refuse_other = false;
    assert(allocate(ctx, dev, &other, 1, &second, (VkDescriptorSetLayout)&layout) == VK_SUCCESS);
    vkr_lanes_flush(&lanes);
    struct vkr_descriptor_set *b = vkr_context_get_object(ctx, 42);
    assert(b && b->pool == &other);
    expected[0] = a->base.handle.descriptor_set;
    expected[1] = b->base.handle.descriptor_set;

    struct vkr_buffer buffer = {
        .base = { .id = 84, .type = VK_OBJECT_TYPE_BUFFER, .handle.buffer = (VkBuffer)(uintptr_t)311 },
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
    assert(w->pBufferInfo->buffer == wire_buffer);
    assert(w->pBufferInfo->offset == 16 && w->pBufferInfo->range == 64);
    assert(!c->pNext && c->srcSet == w->dstSet &&
           c->dstSet == (VkDescriptorSet)(uintptr_t)1001 && c->descriptorCount == 1);
    assert(mtx_trylock(wire_mutex) == thrd_success);
    mtx_unlock(wire_mutex);
    wire_calls++;
}

struct descriptor_wire {
    uint8_t bytes[256];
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

static VKAPI_ATTR void VKAPI_CALL fake_bind(VkCommandBuffer cmd, VkPipelineBindPoint point,
                                           VkPipelineLayout layout, uint32_t first, uint32_t count,
                                           const VkDescriptorSet *sets, uint32_t dynamics,
                                           const uint32_t *offsets)
{
    assert(cmd == (VkCommandBuffer)(uintptr_t)51 && point == VK_PIPELINE_BIND_POINT_GRAPHICS);
    assert(layout == (VkPipelineLayout)(uintptr_t)71 && first == 0 && count == 2);
    assert(sets[0] == (VkDescriptorSet)(uintptr_t)1000 && sets[1] == (VkDescriptorSet)(uintptr_t)1001);
    assert(dynamics == 1 && offsets[0] == 42);
    assert(mtx_trylock(wire_mutex) == thrd_success);
    mtx_unlock(wire_mutex);
    bind_calls++;
}

static VKAPI_ATTR void VKAPI_CALL fake_bind2(VkCommandBuffer cmd, const VkBindDescriptorSetsInfo *info)
{
    assert(info->stageFlags == VK_SHADER_STAGE_VERTEX_BIT && !info->pNext);
    fake_bind(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, info->layout, info->firstSet,
              info->descriptorSetCount, info->pDescriptorSets, info->dynamicOffsetCount,
              info->pDynamicOffsets);
}

static struct descriptor_wire bind_wire(bool v2, uint64_t set)
{
    struct descriptor_wire w = {0};
    put32(&w, v2 ? VK_COMMAND_TYPE_vkCmdBindDescriptorSets2_EXT : VK_COMMAND_TYPE_vkCmdBindDescriptorSets_EXT);
    put32(&w, 0);
    put64(&w, 515);
    if (v2) {
        put64(&w, 1);
        put32(&w, VK_STRUCTURE_TYPE_BIND_DESCRIPTOR_SETS_INFO);
        put64(&w, 0);
        put32(&w, VK_SHADER_STAGE_VERTEX_BIT);
    } else {
        put32(&w, VK_PIPELINE_BIND_POINT_GRAPHICS);
    }
    put64(&w, 516);
    put32(&w, 0); put32(&w, 2); put64(&w, 2); put64(&w, 1); put64(&w, set);
    put32(&w, 1); put64(&w, 1); put32(&w, 42);
    return w;
}

static void test_bind_wire(struct vkr_context *ctx, struct vkr_device *dev)
{
    struct vkr_command_buffer cmd = { .base = {
        .id = 515, .type = VK_OBJECT_TYPE_COMMAND_BUFFER, .handle.command_buffer = (VkCommandBuffer)(uintptr_t)51,
    }, .device = dev };
    struct vkr_pipeline_layout layout = { .base = {
        .id = 516, .type = VK_OBJECT_TYPE_PIPELINE_LAYOUT, .handle.pipeline_layout = (VkPipelineLayout)(uintptr_t)71,
    } };
    vkr_context_add_object(ctx, &cmd.base);
    vkr_context_add_object(ctx, &layout.base);
    dev->proc_table.CmdBindDescriptorSets = fake_bind;
    dev->proc_table.CmdBindDescriptorSets2 = fake_bind2;
    for (unsigned native = 0; native < 2; native++) {
        ctx->decoder.native_descriptor_payloads = native;
        for (unsigned v2 = 0; v2 < 2; v2++) {
            struct descriptor_wire w = bind_wire(v2, 2);
            assert(vkr_context_submit_cmd(ctx, w.bytes, w.size));
            assert(bind_calls == native * 2 + v2 + 1 && !ctx->decoder.native_descriptors);
        }
    }
    const struct descriptor_wire wrong = bind_wire(true, 516);
    assert(!vkr_context_submit_cmd(ctx, wrong.bytes, wrong.size));
    assert(bind_calls == 4 && vkr_context_get_fatal(ctx) && !ctx->decoder.objects_locked &&
           !ctx->decoder.native_descriptors);
    atomic_store(&ctx->cs_fatal_error, false);
    ctx->decoder.native_descriptor_payloads = false;
    assert(vkr_object_table_remove(&ctx->object_table, cmd.base.id, &cmd.base));
    assert(vkr_object_table_remove(&ctx->object_table, layout.base.id, &layout.base));
}

static VkDescriptorSet seen_sets[20];
static uint32_t seen_count;

static VKAPI_ATTR void VKAPI_CALL fake_wire_pending_bind(VkCommandBuffer cmd, VkPipelineBindPoint point,
        VkPipelineLayout layout, uint32_t first, uint32_t count, const VkDescriptorSet *sets,
        uint32_t dynamics, const uint32_t *offsets)
{
    (void)offsets;
    assert(cmd == (VkCommandBuffer)(uintptr_t)59 && point == VK_PIPELINE_BIND_POINT_GRAPHICS);
    assert(layout == (VkPipelineLayout)(uintptr_t)79 && !first && !dynamics);
    assert(count <= 20);
    memcpy(seen_sets, sets, count * sizeof(*sets));
    seen_count = count;
}

/* Immediate bind of freshly allocated sets, no update: the bind goes through the
 * real decoder while the allocation is still queued. */
static struct descriptor_wire pending_bind_wire(uint64_t cmd, uint64_t layout,
                                                uint64_t first_id, uint32_t count)
{
    struct descriptor_wire w = {0};
    put32(&w, VK_COMMAND_TYPE_vkCmdBindDescriptorSets_EXT);
    put32(&w, 0);
    put64(&w, cmd);
    put32(&w, VK_PIPELINE_BIND_POINT_GRAPHICS);
    put64(&w, layout);
    put32(&w, 0); put32(&w, count); put64(&w, count);
    for (uint32_t i = 0; i < count; i++) put64(&w, first_id + i);
    put32(&w, 0); put64(&w, 0);
    return w;
}

static void test_pending_bind_wire(struct vkr_context *ctx, struct vkr_device *dev)
{
    struct vkr_descriptor_pool pool = { .base = {
        .id = 960, .type = VK_OBJECT_TYPE_DESCRIPTOR_POOL, .handle.descriptor_pool = native_pool,
    }, .flags = VK_DESCRIPTOR_POOL_CREATE_FREE_DESCRIPTOR_SET_BIT };
    struct vkr_descriptor_set_layout set_layout = { .base = {
        .id = 961, .type = VK_OBJECT_TYPE_DESCRIPTOR_SET_LAYOUT,
        .handle.descriptor_set_layout = (VkDescriptorSetLayout)(uintptr_t)211,
    } };
    struct vkr_command_pool command_pool = { .base = {
        .id = 962, .type = VK_OBJECT_TYPE_COMMAND_POOL,
    } };
    struct vkr_command_buffer cmd = { .base = {
        .id = 963, .type = VK_OBJECT_TYPE_COMMAND_BUFFER,
        .handle.command_buffer = (VkCommandBuffer)(uintptr_t)59,
    }, .pool = &command_pool, .device = dev };
    struct vkr_pipeline_layout layout = { .base = {
        .id = 964, .type = VK_OBJECT_TYPE_PIPELINE_LAYOUT,
        .handle.pipeline_layout = (VkPipelineLayout)(uintptr_t)79,
    } };
    vkr_context_add_object(ctx, &cmd.base);
    vkr_context_add_object(ctx, &layout.base);
    struct vkr_ring ring = { .dispatch = ctx->dispatch, .started = true };
    struct vkr_lane_ring lanes = { .queue = venus_lanes_create(true, &ring.started),
                                   .ctx = ctx, .ring = &ring, .collect = true };
    assert(lanes.queue);
    vkr_lane_current = &lanes;
    dev->proc_table.CmdBindDescriptorSets = fake_wire_pending_bind;
    alloc_result = VK_SUCCESS;
    /* count 1 is recorded behind the allocation; 17 exceeds the record arrays
     * and runs inline after a drain. */
    for (unsigned wide = 0; wide < 2; wide++) {
        const uint32_t count = wide ? 17 : 1;
        VkDescriptorSet ids[17];
        for (uint32_t i = 0; i < count; i++) ids[i] = (VkDescriptorSet)(uintptr_t)(970 + i);
        if (wide) {
            /* allocate() passes one layout; the published sets use none. */
            assert(allocate(ctx, dev, &pool, 16, ids + 1, VK_NULL_HANDLE) == VK_SUCCESS);
            vkr_lanes_flush(&lanes);
        }
        assert(allocate(ctx, dev, &pool, 1, ids, (VkDescriptorSetLayout)&set_layout) == VK_SUCCESS);
        assert(venus_lanes_pending(lanes.queue) && !vkr_context_get_object(ctx, 970));
        const struct descriptor_wire w = pending_bind_wire(cmd.base.id, layout.base.id, 970, count);
        seen_count = 0;
        vkr_cs_decoder_set_buffer_stream(&ctx->decoder, w.bytes, w.size);
        assert(vkr_cs_decoder_has_command(&ctx->decoder));
        vn_dispatch_command(&ring.dispatch);
        assert(!vkr_context_get_fatal(ctx) && !ctx->decoder.pending_descriptors);
        vkr_cs_decoder_reset(&ctx->decoder);
        assert(wide ? seen_count == count : !seen_count && venus_lanes_pending(lanes.queue));
        vkr_lanes_flush(&lanes);
        assert(seen_count == count && !vkr_context_get_fatal(ctx));
        for (uint32_t i = 0; i < count; i++) {
            const struct vkr_descriptor_set *set = vkr_context_get_object(ctx, 970 + i);
            assert(set && seen_sets[i] == set->base.handle.descriptor_set);
        }
        vkr_descriptor_pool_release(ctx, &pool);
    }
    /* An ID that is neither published nor pending is still fatal. */
    const struct descriptor_wire unknown = pending_bind_wire(cmd.base.id, layout.base.id, 990, 1);
    vkr_cs_decoder_set_buffer_stream(&ctx->decoder, unknown.bytes, unknown.size);
    vn_dispatch_command(&ring.dispatch);
    assert(vkr_context_get_fatal(ctx) && !ctx->decoder.pending_descriptors);
    vkr_cs_decoder_reset(&ctx->decoder);
    atomic_store(&ctx->cs_fatal_error, false);
    vkr_lane_current = NULL;
    venus_lanes_destroy(lanes.queue);
    assert(vkr_object_table_remove(&ctx->object_table, cmd.base.id, &cmd.base));
    assert(vkr_object_table_remove(&ctx->object_table, layout.base.id, &layout.base));
}

static void test_descriptor_wire(struct vkr_context *ctx, struct vkr_device *dev)
{
    struct vkr_buffer buffer = {
        .base = { .id=514, .type=VK_OBJECT_TYPE_BUFFER, .handle.buffer=(VkBuffer)(uintptr_t)311 },
    };
    vkr_context_add_object(ctx, &dev->base);
    vkr_context_add_object(ctx, &buffer.base);
    dev->proc_table.UpdateDescriptorSets = fake_wire_update;
    wire_mutex = &ctx->object_mutex;
    const struct descriptor_wire valid = descriptor_wire(514);
    for (unsigned native = 0; native < 2; native++) {
        ctx->decoder.native_descriptor_payloads = native;
        assert(vkr_context_submit_cmd(ctx, valid.bytes, valid.size));
        assert(wire_calls == native + 1 && !ctx->decoder.objects_locked &&
               !ctx->decoder.native_descriptors);
    }
    assert(vkr_object_table_remove(&ctx->object_table, buffer.base.id, &buffer.base));
    wire_buffer = buffer.base.handle.buffer = (VkBuffer)(uintptr_t)312;
    vkr_context_add_object(ctx, &buffer.base);
    assert(vkr_context_submit_cmd(ctx, valid.bytes, valid.size));
    assert(wire_calls == 3);
    assert(!vkr_cs_decoder_lookup(&ctx->decoder, 514, VK_OBJECT_TYPE_IMAGE_VIEW, true));
    assert(vkr_context_get_fatal(ctx));
    atomic_store(&ctx->cs_fatal_error, false);
    const struct descriptor_wire wrong_type = descriptor_wire(513);
    assert(!vkr_context_submit_cmd(ctx, wrong_type.bytes, wrong_type.size));
    assert(wire_calls == 3 && vkr_context_get_fatal(ctx));
    assert(mtx_trylock(wire_mutex) == thrd_success);
    mtx_unlock(wire_mutex);
    atomic_store(&ctx->cs_fatal_error, false);
    ctx->decoder.native_descriptor_payloads = false;
    dev->proc_table.UpdateDescriptorSets = fake_update;
    assert(vkr_object_table_remove(&ctx->object_table, buffer.base.id, &buffer.base));
    assert(vkr_object_table_remove(&ctx->object_table, dev->base.id, &dev->base));
}

static void test_free_vector(struct vkr_context *ctx, struct vkr_device *dev,
                             struct vkr_descriptor_pool *pool)
{
    VkDescriptorSet ids[6] = {0};
    for (unsigned i = 0; i < 6; i++) ids[i] = (VkDescriptorSet)(uintptr_t)(201 + i);
    assert(allocate(ctx, dev, pool, 6, ids, VK_NULL_HANDLE) == VK_SUCCESS);
    const struct vkr_descriptor_set *first = vkr_context_get_object(ctx, 201);
    const struct vkr_descriptor_set *third = vkr_context_get_object(ctx, 203);
    VkDescriptorSet handles[3] = {(VkDescriptorSet)first, VK_NULL_HANDLE, (VkDescriptorSet)third};
    struct vn_command_vkFreeDescriptorSets args = {
        .device = (VkDevice)dev, .descriptorPool = (VkDescriptorPool)pool,
        .descriptorSetCount = 3, .pDescriptorSets = handles,
    };
    dev->proc_table.FreeDescriptorSets = fake_free;
    free_result = VK_ERROR_OUT_OF_DEVICE_MEMORY;
    ctx->dispatch.dispatch_vkFreeDescriptorSets(&ctx->dispatch, &args);
    assert(args.ret == free_result && pool->live_count == 6 && ctx->set_table.count == 6);
    free_result = VK_SUCCESS;
    handles[2] = handles[0];
    ctx->dispatch.dispatch_vkFreeDescriptorSets(&ctx->dispatch, &args);
    assert(ctx->cs_fatal_error && free_calls == 1 && pool->live_count == 6);
    atomic_store(&ctx->cs_fatal_error, false);
    handles[2] = (VkDescriptorSet)third;
    ctx->dispatch.dispatch_vkFreeDescriptorSets(&ctx->dispatch, &args);
    assert(args.ret == VK_SUCCESS && free_calls == 2 && pool->live_count == 4);
    assert(!vkr_context_get_object(ctx, 201) && !vkr_context_get_object(ctx, 203));
    for (uint32_t i = 0; i < pool->live_count; i++)
        assert(pool->sets[i]->pool_index == i);
    vkr_descriptor_pool_release(ctx, pool);
    assert(!ctx->set_table.count);
}

int main(void)
{
    struct vkr_context ctx = {0};
    assert(vkr_object_table_init(&ctx.object_table));
    assert(vkr_object_table_init(&ctx.set_table));
    assert(mtx_init(&ctx.object_mutex, mtx_plain) == thrd_success);
    assert(vkr_cs_decoder_init(&ctx.decoder, &ctx) == thrd_success);
    ctx.dispatch.data = &ctx;
    ctx.dispatch.decoder = (struct vn_cs_decoder *)&ctx.decoder;
    vkr_context_init_descriptor_pool_dispatch(&ctx);
    vkr_context_init_descriptor_set_dispatch(&ctx);
    vkr_context_init_command_buffer_dispatch(&ctx);

    struct vkr_device dev = { .base = { .id = 513, .type = VK_OBJECT_TYPE_DEVICE,
        .handle.device = native_device },
        .proc_table = { .AllocateDescriptorSets = fake_alloc, .ResetDescriptorPool = fake_reset,
                        .UpdateDescriptorSets = fake_update } };
    struct vkr_descriptor_pool pool = { .base = { .id = 81, .type = VK_OBJECT_TYPE_DESCRIPTOR_POOL,
        .handle.descriptor_pool = native_pool }, .flags = VK_DESCRIPTOR_POOL_CREATE_FREE_DESCRIPTOR_SET_BIT };

    enum { SETS = 64 };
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
        assert(set && set->pool == &pool && pool.sets[set->pool_index] == set);
        assert(set->base.handle.descriptor_set == (VkDescriptorSet)(uintptr_t)(i + 1000));
    }
    test_descriptor_wire(&ctx, &dev);
    test_bind_wire(&ctx, &dev);
    reset_result = VK_ERROR_OUT_OF_DEVICE_MEMORY;
    assert(reset(&ctx, &dev, &pool) == reset_result);
    assert(ctx.set_table.count == SETS);
    reset_result = VK_SUCCESS;
    metrics->sample_batch = true;
    assert(reset(&ctx, &dev, &pool) == VK_SUCCESS);
    assert(metrics->cost[VENUS_DESCRIPTOR_UNPUBLISH].wall.count == 1);
    assert(!ctx.set_table.count);
    assert(pool.cached_count == SETS);

    struct vkr_descriptor_set *cached = pool.sets[pool.capacity - pool.cached_count];
    alloc_result = VK_ERROR_OUT_OF_POOL_MEMORY;
    assert(allocate(&ctx, &dev, &pool, 1, ids, VK_NULL_HANDLE) == alloc_result);
    assert(!ids[0] && pool.sets[pool.capacity-pool.cached_count] == cached && !ctx.set_table.count);
    alloc_result = VK_SUCCESS;
    ids[0] = (VkDescriptorSet)(uintptr_t)31;
    assert(allocate(&ctx, &dev, &pool, 1, ids, VK_NULL_HANDLE) == VK_SUCCESS);
    assert(vkr_context_get_object(&ctx, 31) == cached);
    assert(pool.cached_count == SETS - 1);

    ids[0] = ids[1] = (VkDescriptorSet)(uintptr_t)177;
    assert(allocate(&ctx, &dev, &pool, 2, ids, VK_NULL_HANDLE) == VK_ERROR_OUT_OF_HOST_MEMORY);
    assert(ctx.cs_fatal_error && !ids[0] && !ids[1]);
    assert(!vkr_context_get_object(&ctx, 177));
    assert(vkr_context_get_object(&ctx, 31) == cached);
    assert(metrics->cost[VENUS_DESCRIPTOR_ALLOC_TOTAL].wall.count == 3);
    vkr_descriptor_pool_release(&ctx, &pool);
    assert(!pool.cached_count && !pool.sets && !pool.live_count && !pool.capacity);
    assert(!ctx.set_table.count);
    venus_ring_metrics = NULL;
    atomic_store(&ctx.cs_fatal_error, false);
    test_pending_allocation(&ctx, &dev);
    test_pending_bind_wire(&ctx, &dev);
    test_descriptor_lanes(&ctx, &dev, &pool);
    vkr_descriptor_pool_release(&ctx, &pool);
    assert(!ctx.set_table.count);
    test_free_vector(&ctx, &dev, &pool);
    free(metrics);
    vkr_cs_decoder_fini(&ctx.decoder);
    mtx_destroy(&ctx.object_mutex);
    vkr_object_table_fini(&ctx.object_table, NULL);
    vkr_object_table_fini(&ctx.set_table, NULL);
    puts("venus-descriptor-pool: wire translation, rejection, publication, reset/cache and timing passed");
    return 0;
}
