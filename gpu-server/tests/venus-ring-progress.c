/* SPDX-License-Identifier: MIT */
#include <assert.h>
#include <inttypes.h>
#include <sched.h>
#include <stdio.h>
#include <time.h>

#include "vkr_context.h"
#include "vkr_ring.h"
#include "vkr_transport.h"

#define IDLE_NS UINT64_C(1000000)
#define DEADLINE_NS UINT64_C(1000000000)
#define RING_BYTES 4096u

struct ring_shm {
    atomic_uint head, tail, status;
    uint32_t buf[RING_BYTES / sizeof(uint32_t)];
    uint32_t reply;
};

static uint64_t monotonic(void)
{
    struct timespec ts;
    assert(clock_gettime(CLOCK_MONOTONIC, &ts) == 0);
    return (uint64_t)ts.tv_sec * UINT64_C(1000000000) + ts.tv_nsec;
}

static void wait_word(const atomic_uint *word, uint32_t mask, uint32_t want)
{
    const uint64_t start = monotonic();
    while ((atomic_load_explicit(word, memory_order_acquire) & mask) != want) {
        assert(monotonic() - start < DEADLINE_NS);
        sched_yield();
    }
}

static uint32_t submit(struct ring_shm *shm, struct vkr_ring *ring, uint32_t pos,
                       unsigned count, uint64_t *last_notify)
{
    const uint32_t cmd[] = { VK_COMMAND_TYPE_vkSeekReplyCommandStreamMESA_EXT, 0, 0, 0 };
    assert(count * sizeof(cmd) <= RING_BYTES);
    for (unsigned i = 0; i < count; i++, pos += sizeof(cmd))
        memcpy((uint8_t *)shm->buf + (pos & (RING_BYTES - 1)), cmd, sizeof(cmd));
    atomic_store_explicit(&shm->tail, pos, memory_order_seq_cst);
    if (atomic_load_explicit(&shm->status, memory_order_seq_cst) & VK_RING_STATUS_IDLE_BIT_MESA) {
        const uint64_t now = monotonic();
        if (now - *last_notify >= IDLE_NS) {
            *last_notify = now;
            vkr_ring_notify(ring);
        }
    }
    return pos;
}

int main(void)
{
    struct vkr_context ctx = { .ctx_id = 1, .dispatch = { .data = &ctx } };
    atomic_init(&ctx.wait_ring.active, false);
    assert(mtx_init(&ctx.wait_ring.mutex, mtx_plain) == thrd_success);
    assert(cnd_init(&ctx.wait_ring.cond) == thrd_success);
    assert(mtx_init(&ctx.ring_mutex, mtx_plain) == thrd_success);
    list_inithead(&ctx.rings);
    vkr_context_init_transport_dispatch(&ctx);

    struct ring_shm shm = {0};
    struct vkr_resource res = { .fd_type = VIRGL_RESOURCE_FD_SHM, .u.data = (uint8_t *)&shm,
                                .size = sizeof(shm) };
    const struct vkr_ring_layout layout = {
        .resource = &res,
        .head = VKR_REGION_INIT(offsetof(struct ring_shm, head), sizeof(shm.head)),
        .tail = VKR_REGION_INIT(offsetof(struct ring_shm, tail), sizeof(shm.tail)),
        .status = VKR_REGION_INIT(offsetof(struct ring_shm, status), sizeof(shm.status)),
        .buffer = VKR_REGION_INIT(offsetof(struct ring_shm, buf), RING_BYTES),
        .extra = VKR_REGION_INIT(offsetof(struct ring_shm, reply), sizeof(shm.reply)),
    };
    struct vkr_ring *ring = vkr_ring_create(&layout, &ctx, IDLE_NS);
    assert(ring);
    ring->id = 1;
    list_addtail(&ring->head, &ctx.rings);
    vkr_cs_encoder_set_stream(&ring->encoder, &res, layout.extra.begin, sizeof(shm.reply));
    vkr_ring_start(ring);
    assert(ring->started);

    uint64_t last_notify = 0;
    uint32_t pos = 0;
    for (unsigned cycle = 0; cycle < 12; cycle++) {
        wait_word(&shm.status, VK_RING_STATUS_IDLE_BIT_MESA, VK_RING_STATUS_IDLE_BIT_MESA);
        /* A guest deliberately suppresses doorbells for one idle interval.
         * Drain first, then issue small bursts that cross the wrap boundary. */
        for (unsigned b = 0; b < 100; b++) {
            pos = submit(&shm, ring, pos, 4, &last_notify);
            if (!b) {
                struct vn_command_vkWaitRingSeqnoMESA wait = { .ring = ring->id, .seqno = pos };
                ctx.dispatch.dispatch_vkWaitRingSeqnoMESA(&ctx.dispatch, &wait);
            }
            wait_word(&shm.head, UINT32_MAX, pos);
            assert(!vkr_context_get_fatal(&ctx));
        }
    }
    wait_word(&shm.status, VK_RING_STATUS_IDLE_BIT_MESA, VK_RING_STATUS_IDLE_BIT_MESA);
    struct vn_command_vkWaitRingSeqnoMESA invalid = { .ring = ring->id, .seqno = pos + 16 };
    ctx.dispatch.dispatch_vkWaitRingSeqnoMESA(&ctx.dispatch, &invalid);
    assert(vkr_context_get_fatal(&ctx));
    assert(atomic_load(&shm.head) == pos);
    assert(vkr_ring_stop(ring));
    vkr_cs_encoder_fini(&ring->encoder);
    vkr_cs_decoder_fini(&ring->decoder);
    vkr_ring_destroy(ring);
    cnd_destroy(&ctx.wait_ring.cond);
    mtx_destroy(&ctx.wait_ring.mutex);
    mtx_destroy(&ctx.ring_mutex);
    printf("Venus ring: %" PRIu32 " bytes across wraps and throttled idle transitions PASS\n", pos);
}
