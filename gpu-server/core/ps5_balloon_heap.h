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

struct ps5_balloon_ops {
    int (*take)(void *, struct ps5_balloon_group *);
    int (*map)(void *, void *, uint64_t);
    int (*unmap)(void *, void *);
    int (*put)(void *, uint64_t, uint64_t);
    void *opaque;
};

/* No GPU work can be submitted until the entire BO has been mapped.  A failed
 * map keeps the ownership token so rollback can retry a failed unmap/PUT. */
static inline int
ps5_balloon_take_map(const struct ps5_balloon_ops *ops, struct ps5_balloon_group *group, void *va)
{
    int rc = ops->take(ops->opaque, group);
    if (rc) return rc;
    group->taken = true;
    group->va = va;
    if (!group->epoch || group->guest_off % PS5_BALLOON_GROUP_BYTES ||
        group->sdk_offset % PS5_BALLOON_GROUP_BYTES || group->pa % PS5_BALLOON_GROUP_BYTES)
        return -EINVAL;
    rc = ops->map(ops->opaque, va, group->sdk_offset);
    if (!rc) group->mapped = true;
    return rc;
}

/* Caller proves the marker passed every submission using the BO, normally by
 * the RADV deferred-free queue.  False is an absolute ban on unmap and PUT. */
static inline int
ps5_balloon_retire_return(const struct ps5_balloon_ops *ops, struct ps5_balloon_group *group, bool retired)
{
    if (!group->taken) return 0;
    if (!retired) return -EBUSY;
    if (group->mapped) {
        const int rc = ops->unmap(ops->opaque, group->va);
        if (rc) return rc;
        group->mapped = false;
    }
    const int rc = ops->put(ops->opaque, group->guest_off, group->epoch);
    if (!rc) group->taken = false;
    return rc;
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
