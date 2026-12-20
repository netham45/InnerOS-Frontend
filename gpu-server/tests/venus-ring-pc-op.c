/* 0166: the PC sampler's op slot of a real ring thread holds the type of the command while its handler runs and VENUS_PC_OP_BETWEEN as soon as it returned, before
 * the head is published: a sample in the batch copy, the head publication or the end of the batch is not the last command's.  The ring runs on its own thread with
 * the sampler on for its context (PS5WL_VENUS_PROFILE="0 1 13"); the handler hands the slot's address to the test, which reads it once the head has moved: the
 * slot is written before the sequentially consistent head store, so the value the test sees is the one the publication followed (without 0166 it is still the
 * command type). */
#define _POSIX_C_SOURCE 200809L
#include "venus_metrics.h"
#include "vkr_context.h"
#include "vkr_ring.h"

#include <assert.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

enum { RING_BYTES = 128 * 1024, CTRL_BYTES = 16, REPLY_BYTES = 16, COMMANDS = 3, COMMAND_BYTES = 16 };

static _Atomic(_Atomic uint32_t *) slot;
static atomic_uint handled, wrong_in_handler;

static void handler(UNUSED struct vn_dispatch_context *dispatch, UNUSED struct vn_command_vkEnumerateInstanceVersion *args)
{
    struct venus_metrics *m = venus_ring_metrics;
    assert(m && m->pc_op);
    if (atomic_load_explicit(m->pc_op, memory_order_relaxed) != VK_COMMAND_TYPE_vkEnumerateInstanceVersion_EXT)
        atomic_fetch_add(&wrong_in_handler, 1);
    atomic_store_explicit(&slot, m->pc_op, memory_order_release);
    atomic_fetch_add(&handled, 1);
}

static void sleep_ms(long ms)
{
    const struct timespec nap = { .tv_nsec = ms * 1000000 };
    nanosleep(&nap, NULL);
}

int main(void)
{
    setenv("PS5WL_VENUS_PROFILE", "0 1 13", 1);
    venus_profile_start();

    struct vkr_context c = { .ctx_id = 13 };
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
    struct vkr_ring_layout layout = {
        .resource = &memory, .head = {0, 4}, .tail = {4, 8}, .status = {8, 12},
        .buffer = {CTRL_BYTES, CTRL_BYTES + RING_BYTES}, .extra = {12, 16},
    };
    struct vkr_ring *ring = vkr_ring_create(&layout, &c, UINT64_C(1) << 40);
    assert(ring);
    ring->id = 7;
    list_add(&ring->head, &c.rings);
    vkr_cs_encoder_set_stream(&ring->encoder, &memory, CTRL_BYTES + RING_BYTES, REPLY_BYTES);

    /* The ring's thread starts with the buffer empty; it picks up whatever the tail then shows. */
    vkr_ring_start(ring);
    assert(ring->started);
    sleep_ms(50);

    uint32_t tail = 0;
    for (unsigned round = 0; round < 40; round++) {
        const unsigned before = atomic_load(&handled);
        /* COMMANDS commands behind one tail store: one batch (or a few), each with a published head after it, none with a reply. */
        for (unsigned i = 0; i < COMMANDS; i++) {
            const uint32_t command[4] = { VK_COMMAND_TYPE_vkEnumerateInstanceVersion_EXT, 0, 1, 0 }; /* type, flags, simple pointer (64 bit, nonzero) */
            memcpy(mem + CTRL_BYTES + ((tail + i * COMMAND_BYTES) & (RING_BYTES - 1)), command, sizeof(command));
        }
        tail += COMMANDS * COMMAND_BYTES;
        atomic_store((atomic_uint *)ring->control.tail, tail);
        for (unsigned waited = 0; vkr_ring_load_head(ring) != tail; waited++) {
            assert(waited < 5000);
            sleep_ms(1);
        }
        assert(atomic_load(&handled) == before + COMMANDS);
        _Atomic uint32_t *s = atomic_load_explicit(&slot, memory_order_acquire);
        assert(s);
        const uint32_t seen = atomic_load_explicit(s, memory_order_relaxed);
        if (seen != VENUS_PC_OP_BETWEEN) {
            fprintf(stderr, "round %u: the slot holds %u after the head moved to %u, not VENUS_PC_OP_BETWEEN\n", round, seen, tail);
            return 1;
        }
    }
    assert(!atomic_load(&wrong_in_handler));
    printf("ok: %u commands, the slot was the command's inside the handler and VENUS_PC_OP_BETWEEN once the head had moved\n", atomic_load(&handled));

    assert(vkr_ring_stop(ring));
    vkr_cs_encoder_fini(&ring->encoder);
    vkr_cs_decoder_fini(&ring->decoder);
    vkr_ring_destroy(ring);
    venus_profile_stop();
    return 0;
}
