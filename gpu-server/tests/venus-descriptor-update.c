/* vkUpdateDescriptorSets read in one pass (vkr_cs_decoder_read_update) against the generated decoder: for random commands, whole, cut short and with bytes changed, whatever the one-pass
 * reader accepts is what the generated decoder makes of the same bytes, and whatever it refuses it leaves untouched and unreported.  The usual commands must be accepted. */
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "vkr_context.h"
#include "venus-protocol/vn_protocol_renderer_descriptor_set.h"

enum { DEVICE = 513, SETS = 9000, BUFFERS = 20000, SAMPLERS = 30000, IMAGES = 40000, VIEWS = 50000, EACH = 200, MOVED = 1 << 21 };

static struct vkr_object objects[5][EACH], device, moved;
static uint32_t rng = 0x2545f491;

static unsigned rnd(unsigned n)
{
    rng ^= rng << 13;
    rng ^= rng >> 17;
    rng ^= rng << 5;
    return rng % n;
}

static uint8_t wire[64 * 1024];
static size_t len;
static void u32(uint32_t v) { memcpy(wire + len, &v, 4); len += 4; }
static void u64(uint64_t v) { memcpy(wire + len, &v, 8); len += 8; }

static uint64_t set_id(void) { return SETS + rnd(EACH); }

static void write_set(uint64_t set, VkDescriptorType type, uint32_t count)
{
    u32(VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET);
    u64(0);
    u64(set);
    u32(rnd(16));
    u32(rnd(4));
    u32(count);
    u32(type);
    const bool image = type <= VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, view = type == VK_DESCRIPTOR_TYPE_UNIFORM_TEXEL_BUFFER;
    u64(image ? count : 0);
    for (uint32_t i = 0; image && i < count; i++) {
        u64(type == VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE ? 0 : SAMPLERS + rnd(EACH));
        u64(rnd(50) ? IMAGES + rnd(EACH) : MOVED);
        u32(VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
    }
    u64(!image && !view ? count : 0);
    for (uint32_t i = 0; !image && !view && i < count; i++) {
        u64(rnd(20) ? BUFFERS + rnd(EACH) : 0);
        u64(rnd(1 << 20));
        u64(rnd(8) ? rnd(65536) : VK_WHOLE_SIZE);
    }
    u64(view ? count : 0);
    for (uint32_t i = 0; view && i < count; i++)
        u64(VIEWS + rnd(EACH));
}

static void command(unsigned writes, unsigned most)
{
    static const VkDescriptorType types[] = { VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE,
        VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER_DYNAMIC, VK_DESCRIPTOR_TYPE_UNIFORM_TEXEL_BUFFER };
    len = 0;
    u64(DEVICE);
    u32(writes);
    u64(writes);
    uint64_t set = set_id();
    for (unsigned i = 0; i < writes; i++) {
        if (!rnd(6)) set = set_id();
        write_set(set, types[rnd(6)], 1 + rnd(most));
    }
    u32(0);
    u64(0);
}

static void same_writes(const struct vn_command_vkUpdateDescriptorSets *a, const struct vn_command_vkUpdateDescriptorSets *b)
{
    assert(a->device == b->device && a->descriptorWriteCount == b->descriptorWriteCount);
    assert(!a->descriptorCopyCount && !b->descriptorCopyCount && !a->pDescriptorCopies && !b->pDescriptorCopies);
    for (uint32_t i = 0; i < a->descriptorWriteCount; i++) {
        const VkWriteDescriptorSet *x = &a->pDescriptorWrites[i], *y = &b->pDescriptorWrites[i];
        assert(x->sType == y->sType && !x->pNext && !y->pNext && x->dstSet == y->dstSet && x->dstBinding == y->dstBinding && x->dstArrayElement == y->dstArrayElement &&
               x->descriptorCount == y->descriptorCount && x->descriptorType == y->descriptorType);
        assert(!x->pImageInfo == !y->pImageInfo && !x->pBufferInfo == !y->pBufferInfo && !x->pTexelBufferView == !y->pTexelBufferView);
        for (uint32_t j = 0; j < x->descriptorCount; j++) {
            if (x->pImageInfo)
                assert(x->pImageInfo[j].sampler == y->pImageInfo[j].sampler && x->pImageInfo[j].imageView == y->pImageInfo[j].imageView &&
                       x->pImageInfo[j].imageLayout == y->pImageInfo[j].imageLayout);
            if (x->pBufferInfo)
                assert(x->pBufferInfo[j].buffer == y->pBufferInfo[j].buffer && x->pBufferInfo[j].offset == y->pBufferInfo[j].offset &&
                       x->pBufferInfo[j].range == y->pBufferInfo[j].range);
            if (x->pTexelBufferView)
                assert(x->pTexelBufferView[j] == y->pTexelBufferView[j]);
        }
    }
}

/* Whether the one-pass reader took the command. */
static bool check(struct vkr_context *c, const uint8_t *bytes, size_t size)
{
    struct vkr_cs_decoder one, generic;
    assert(vkr_cs_decoder_init(&one, c) == thrd_success && vkr_cs_decoder_init(&generic, c) == thrd_success);
    struct vn_command_vkUpdateDescriptorSets a = { .descriptor_handles_native = true }, b = { .descriptor_handles_native = true };
    vkr_cs_decoder_set_buffer_stream(&one, bytes, size);
    const bool taken = vkr_cs_decoder_read_update(&one, &a);
    assert(!atomic_load(&c->cs_fatal_error));
    if (taken) {
        vkr_cs_decoder_set_buffer_stream(&generic, bytes, size);
        vkr_cs_decoder_lock_objects(&generic);
        vn_decode_vkUpdateDescriptorSets_args_temp((struct vn_cs_decoder *)&generic, &b);
        vkr_cs_decoder_unlock_objects(&generic);
        assert(!atomic_load(&c->cs_fatal_error) && generic.cur == one.cur);
        same_writes(&a, &b);
    } else {
        assert(one.cur == bytes);
    }
    vkr_cs_decoder_fini(&one);
    vkr_cs_decoder_fini(&generic);
    return taken;
}

static void add(struct vkr_object_table *t, struct vkr_object *o, uint64_t id, VkObjectType type, uint64_t native)
{
    *o = (struct vkr_object){ .id = id, .type = type, .handle.u64 = native };
    assert(vkr_object_table_insert(t, id, o));
}

int main(void)
{
    struct vkr_context *c = calloc(1, sizeof(*c));
    assert(c && mtx_init(&c->object_mutex, mtx_plain) == thrd_success);
    assert(vkr_object_table_init(&c->object_table) && vkr_object_table_init(&c->set_table));
    static const struct { uint64_t id; VkObjectType type; } kinds[5] = { { SETS, VK_OBJECT_TYPE_DESCRIPTOR_SET }, { BUFFERS, VK_OBJECT_TYPE_BUFFER },
        { SAMPLERS, VK_OBJECT_TYPE_SAMPLER }, { IMAGES, VK_OBJECT_TYPE_IMAGE_VIEW }, { VIEWS, VK_OBJECT_TYPE_BUFFER_VIEW } };
    for (unsigned k = 0; k < 5; k++)
        for (unsigned i = 0; i < EACH; i++)
            add(k ? &c->object_table : &c->set_table, &objects[k][i], kinds[k].id + i, kinds[k].type, 1000000 * (k + 1) + i);
    add(&c->object_table, &device, DEVICE, VK_OBJECT_TYPE_DEVICE, 13);
    /* an image view whose directory entry serves another block: it is found in the overflow */
    static struct vkr_object holder;
    add(&c->object_table, &holder, ((uint64_t)MOVED ^ ((uint64_t)VKR_OT_DIR_SIZE << VKR_OT_LEAF_BITS)) + 1, VK_OBJECT_TYPE_IMAGE_VIEW, 77);
    add(&c->object_table, &moved, MOVED, VK_OBJECT_TYPE_IMAGE_VIEW, 78);
    assert(c->object_table.ovf.count == 1);

    unsigned accepted = 0, cut = 0, changed = 0;
    for (unsigned i = 0; i < 20000; i++) {
        command(1 + rnd(12), 1 + rnd(5));
        const bool taken = check(c, wire, len);
        assert(taken);
        accepted++;
        uint8_t *copy = malloc(len);                       /* its own allocation: a sanitizer sees a read past the end */
        assert(copy);
        const size_t shorter = rnd(len);
        memcpy(copy, wire, len);
        uint8_t *tail = malloc(shorter ? shorter : 1);
        assert(tail);
        memcpy(tail, wire, shorter);
        assert(!check(c, tail, shorter));
        cut++;
        copy[rnd(len)] ^= 1u << rnd(8);
        if (rnd(2)) copy[rnd(len)] = rnd(256);
        changed += check(c, copy, len);
        free(copy);
        free(tail);
    }
    /* what it leaves to the generated decoder */
    command(33, 1);
    assert(!check(c, wire, len));                          /* more writes than it holds */
    len = 0; u64(DEVICE); u32(1); u64(1); write_set(SETS, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, 65); u32(0); u64(0);
    assert(!check(c, wire, len));                          /* more descriptors than it holds */
    len = 0; u64(DEVICE); u32(1); u64(1); write_set(SETS, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, 64); u32(0); u64(0);
    assert(check(c, wire, len));
    len = 0; u64(DEVICE); u32(1); u64(1); write_set(BUFFERS, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 1); u32(0); u64(0);
    assert(!check(c, wire, len));                          /* a set ID that names something else */
    len = 0; u64(BUFFERS); u32(1); u64(1); write_set(SETS, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 1); u32(0); u64(0);
    assert(!check(c, wire, len));                          /* a device ID that names something else */
    len = 0; u64(DEVICE); u32(0); u64(0); u32(1); u64(1);
    assert(!check(c, wire, len));                          /* copies */
    printf("venus-descriptor-update: %u commands read, %u cut ones refused, %u of the changed ones still valid and read alike\n", accepted, cut, changed);
    return 0;
}
