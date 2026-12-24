/* A destroyed ring frees its decoder: vkr_ring_destroy did not call vkr_cs_decoder_fini, so every ring that had decoded a command kept its temp
 * pool (at least 4 KiB, up to the largest command's) for ever; the console created and destroyed a Venus context every 5.5 s (a desktop query).
 * 1,000 rings, each decoding commands on its own thread, must leave the heap where it was.  And a live decoder keeps at most 256 KiB of its
 * temp pool between streams (vkr 0206): one large vkUpdateDescriptorSets left 32 MiB on it for its life. */
#define _POSIX_C_SOURCE 200809L
#include "vkr_context.h"
#include "vkr_ring.h"

#include <assert.h>
#include <malloc.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

/* bytes the process heap holds: its arena blocks and its blocks of their own mapping (large ones) */
static size_t heap_bytes(void)
{
    const struct mallinfo2 m = mallinfo2();
    return m.uordblks + m.hblkhd;
}

enum { RING_BYTES = 64 * 1024, CTRL_BYTES = 16, REPLY_BYTES = 16, COMMAND_BYTES = 16, RINGS = 1000 };

static atomic_uint handled;

static void handler(UNUSED struct vn_dispatch_context *dispatch, UNUSED struct vn_command_vkEnumerateInstanceVersion *args)
{
    atomic_fetch_add(&handled, 1);
}

static void one_ring(struct vkr_context *c, struct vkr_resource *memory, unsigned char *mem)
{
    struct vkr_ring_layout layout = {
        .resource = memory, .head = {0, 4}, .tail = {4, 8}, .status = {8, 12},
        .buffer = {CTRL_BYTES, CTRL_BYTES + RING_BYTES}, .extra = {12, 16},
    };
    memset(mem, 0, CTRL_BYTES);
    struct vkr_ring *ring = vkr_ring_create(&layout, c, UINT64_C(1) << 40);
    assert(ring);
    list_add(&ring->head, &c->rings);
    vkr_cs_encoder_set_stream(&ring->encoder, memory, CTRL_BYTES + RING_BYTES, REPLY_BYTES);
    vkr_ring_start(ring);
    const unsigned before = atomic_load(&handled);
    const uint32_t command[4] = { VK_COMMAND_TYPE_vkEnumerateInstanceVersion_EXT, 0, 1, 0 };   /* type, flags, a non-null out pointer */
    memcpy(mem + CTRL_BYTES, command, sizeof(command));
    atomic_store((atomic_uint *)ring->control.tail, COMMAND_BYTES);
    for (unsigned waited = 0; vkr_ring_load_head(ring) != COMMAND_BYTES; waited++) {
        assert(waited < 5000);
        const struct timespec nap = { .tv_nsec = 100000 };
        nanosleep(&nap, NULL);
    }
    assert(atomic_load(&handled) == before + 1);
    assert(ring->decoder.temp_pool.buffer_count);   /* the decode used the temp pool: there is something to leak */
    assert(vkr_ring_stop(ring));
    vkr_cs_encoder_fini(&ring->encoder);
    vkr_ring_destroy(ring);
}

int main(void)
{
    struct vkr_context c = { .ctx_id = 21 };
    assert(mtx_init(&c.object_mutex, mtx_plain) == thrd_success);
    assert(mtx_init(&c.resource_mutex, mtx_plain) == thrd_success);
    assert(mtx_init(&c.lane_guard, mtx_plain) == thrd_success);
    assert(mtx_init(&c.wait_ring.mutex, mtx_plain) == thrd_success);
    assert(cnd_init(&c.wait_ring.cond) == thrd_success);
    list_inithead(&c.rings);
    assert(vkr_object_table_init(&c.object_table));
    assert(vkr_object_table_init(&c.set_table));
    c.resource_table = _mesa_hash_table_create(NULL, _mesa_hash_u32, _mesa_key_u32_equal);
    assert(c.resource_table);
    assert(vkr_cs_decoder_init(&c.decoder, &c) == thrd_success);
    c.dispatch.data = &c;
    c.dispatch.decoder = (struct vn_cs_decoder *)&c.decoder;
    c.dispatch.dispatch_vkEnumerateInstanceVersion = handler;

    unsigned char *mem = calloc(1, CTRL_BYTES + RING_BYTES + REPLY_BYTES);
    assert(mem);
    struct vkr_resource memory = {
        .res_id = 1, .fd_type = VIRGL_RESOURCE_FD_SHM, .u.data = mem, .size = CTRL_BYTES + RING_BYTES + REPLY_BYTES,
    };
    assert(_mesa_hash_table_insert(c.resource_table, &memory.res_id, &memory));

    for (unsigned i = 0; i < 20; i++) one_ring(&c, &memory, mem);   /* warm up: thread caches, the allocator's own arenas */
    const size_t before = heap_bytes();
    for (unsigned i = 0; i < RINGS; i++) one_ring(&c, &memory, mem);
    const size_t after = heap_bytes();
    const long long grown = (long long)after - (long long)before;
    printf("venus-ring-destroy-leak: %u rings, heap grew %lld bytes\n", RINGS, grown);
    if (grown > 256 * 1024) {
        fprintf(stderr, "venus-ring-destroy-leak: the heap grew %lld bytes over %u rings: a destroyed ring keeps memory\n", grown, RINGS);
        return 1;
    }

    struct vkr_cs_decoder dec;
    assert(vkr_cs_decoder_init(&dec, &c) == thrd_success);
    assert(vkr_cs_decoder_alloc_temp(&dec, 1000));
    vkr_cs_decoder_reset(&dec);
    assert(dec.temp_pool.buffer_count == 1);                    /* a small buffer stays for the next stream */
    const size_t held = heap_bytes();
    assert(vkr_cs_decoder_alloc_temp(&dec, 32u << 20));
    vkr_cs_decoder_reset(&dec);
    const long long kept = (long long)heap_bytes() - (long long)held;
    printf("venus-ring-destroy-leak: a decoder that decoded 32 MiB of temp data keeps %lld bytes after its reset\n", kept);
    if (dec.temp_pool.buffer_count || kept > 256 * 1024) {
        fprintf(stderr, "venus-ring-destroy-leak: the decoder kept %lld bytes (%u buffers) of a 32 MiB temp allocation\n", kept, dec.temp_pool.buffer_count);
        return 1;
    }
    vkr_cs_decoder_fini(&dec);
    return 0;
}
