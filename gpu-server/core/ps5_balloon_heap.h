/* SPDX-License-Identifier: MIT */
#ifndef PS5_BALLOON_HEAP_H
#define PS5_BALLOON_HEAP_H

#include <errno.h>
#include <stdbool.h>
#include <stdint.h>
#include <stddef.h>

#define PS5_BALLOON_GROUP_BYTES UINT64_C(16384)
/* The caller's BO may end between groups; the SDK map covers whole groups. */
static inline uint64_t
ps5_balloon_group_count(uint64_t bytes)
{
    return bytes ? (bytes - 1) / PS5_BALLOON_GROUP_BYTES + 1 : 0;
}
/* Mirrored from the core's versioned LP64 control ABI: gpud and RADV do not
 * include the kernel tree.  The compositor dispatches this through its bound
 * ps5wl_core_ctl channel. */
#define PS5_BALLOON_CTL_OP 20u
#define PS5_BALLOON_TARGET 1u
#define PS5_BALLOON_GET 2u
#define PS5_BALLOON_PUT 3u
#define PS5_BALLOON_QUERY 4u
struct ps5_balloon_ctl {
    uint32_t size, cmd, flags, pad;
    uint64_t target_pages, guest_off, sdk_offset, pa, epoch, reclaim_off, actual_pages;
};
_Static_assert(sizeof(struct ps5_balloon_ctl) == 72, "balloon ctl ABI");

/* A group is owned by the guest before TAKE and after PUT.  SDK offsets come
 * only from the core's authenticated retained-donor registry, never from PA. */
struct ps5_balloon_group {
    uint64_t guest_off, epoch, sdk_offset, pa;
    void *va;
    bool taken, mapped;
};

/* map / unmap cover `bytes` (a whole number of groups): runs of groups whose SDK offsets are consecutive are one SDK call. */
struct ps5_balloon_ops {
    int (*take)(void *, struct ps5_balloon_group *);
    int (*map)(void *, void *va, uint64_t bytes, uint64_t sdk_offset);
    int (*unmap)(void *, void *va, uint64_t bytes);
    int (*put)(void *, uint64_t, uint64_t);
    void *opaque;
};

/* TAKE `count` groups for one buffer at base + i * group (stops at the first refusal; the groups taken so far stay taken and must be retired).  A buffer is
 * a chain of 16 KiB groups of the guest's RAM at one contiguous GPU address: the GPU translates per page, so the pieces need no physical adjacency. */
static inline int
ps5_balloon_take_many(const struct ps5_balloon_ops *ops, struct ps5_balloon_group *groups, uint32_t count, void *base, uint32_t *taken)
{
    *taken = 0;
    for (uint32_t i = 0; i < count; i++) {
        struct ps5_balloon_group *group = &groups[i];
        const int rc = ops->take(ops->opaque, group);
        if (rc) return rc;
        group->taken = true;
        group->va = (uint8_t *)base + (uint64_t)i * PS5_BALLOON_GROUP_BYTES;
        ++*taken;
        if (!group->epoch || group->guest_off % PS5_BALLOON_GROUP_BYTES ||
            group->sdk_offset % PS5_BALLOON_GROUP_BYTES || group->pa % PS5_BALLOON_GROUP_BYTES)
            return -EINVAL;
    }
    return 0;
}

/* Map every taken group; a run whose SDK offsets are consecutive is mapped with one call.  No GPU work can be submitted until the entire buffer is mapped.  A
 * failed map leaves the groups before it mapped and every group's ownership token, so the rollback can retry a failed unmap/PUT. */
static inline int
ps5_balloon_map_many(const struct ps5_balloon_ops *ops, struct ps5_balloon_group *groups, uint32_t count)
{
    for (uint32_t i = 0; i < count;) {
        uint32_t j = i + 1;
        while (j < count && groups[j].sdk_offset == groups[j - 1].sdk_offset + PS5_BALLOON_GROUP_BYTES)
            j++;
        const int rc = ops->map(ops->opaque, groups[i].va, (uint64_t)(j - i) * PS5_BALLOON_GROUP_BYTES, groups[i].sdk_offset);
        if (rc) return rc;
        for (uint32_t k = i; k < j; k++) groups[k].mapped = true;
        i = j;
    }
    return 0;
}

/* Caller proves the marker passed every submission using the buffer, normally by the RADV deferred-free queue.  False is an absolute ban on unmap and PUT.
 * Unmaps each run of mapped groups with one call, then PUTs every taken group whose view is gone.  Idempotent: a refused unmap or PUT leaves exactly the
 * groups it names, and the first error is returned. */
static inline int
ps5_balloon_retire_many(const struct ps5_balloon_ops *ops, struct ps5_balloon_group *groups, uint32_t count, bool retired)
{
    int first = 0;
    if (!retired) return -EBUSY;
    for (uint32_t i = 0; i < count;) {
        if (!groups[i].mapped) { i++; continue; }
        uint32_t j = i + 1;
        while (j < count && groups[j].mapped) j++;
        const int rc = ops->unmap(ops->opaque, groups[i].va, (uint64_t)(j - i) * PS5_BALLOON_GROUP_BYTES);
        if (rc) { if (!first) first = rc; }
        else for (uint32_t k = i; k < j; k++) groups[k].mapped = false;
        i = j;
    }
    for (uint32_t i = 0; i < count; i++) {
        if (!groups[i].taken || groups[i].mapped) continue;
        const int rc = ops->put(ops->opaque, groups[i].guest_off, groups[i].epoch);
        if (rc) { if (!first) first = rc; }
        else groups[i].taken = false;
    }
    return first;
}

/* The GPU queue detaches completed loans under its short deferred mutex,
 * then visits this list after releasing both deferred and submit locks.
 * Refused SDK unmaps/core PUTs remain on the separate retry list; they do
 * not count toward the ordinary deferred-free cap or block later BO frees. */
struct ps5_balloon_retry_node {
    struct ps5_balloon_retry_node *next;
};

static inline struct ps5_balloon_retry_node *
ps5_balloon_retry_visit(struct ps5_balloon_retry_node *list,
                        bool (*retire)(struct ps5_balloon_retry_node *, void *), void *opaque)
{
    struct ps5_balloon_retry_node *failed = NULL;
    while (list) {
        struct ps5_balloon_retry_node *node = list;
        list = node->next;
        if (!retire(node, opaque)) {
            node->next = failed;
            failed = node;
        }
    }
    return failed;
}

#endif
