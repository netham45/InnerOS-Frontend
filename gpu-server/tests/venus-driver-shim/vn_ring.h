/* The driver ring the generated vn_submit_* and vn_call_* helpers use: declared so they compile; the lifecycle test calls only the vn_encode_* functions. */
#ifndef VN_RING_SHIM_H
#define VN_RING_SHIM_H

#include "vn_cs.h"

#define VN_SUBMIT_LOCAL_CMD_SIZE 128
#define VN_TRACE_FUNC() ((void)0)

struct vn_ring {
    int unused;
};
struct vn_ring_submit_command {
    int unused;
};

static inline struct vn_cs_encoder *vn_ring_submit_command_init(struct vn_ring *ring, struct vn_ring_submit_command *submit, void *cmd_data, size_t cmd_size, size_t reply_size)
{
    (void)ring; (void)submit; (void)cmd_data; (void)cmd_size; (void)reply_size;
    return NULL;
}
static inline void vn_ring_submit_command(struct vn_ring *ring, struct vn_ring_submit_command *submit) { (void)ring; (void)submit; }
static inline struct vn_cs_decoder *vn_ring_get_command_reply(struct vn_ring *ring, struct vn_ring_submit_command *submit)
{
    (void)ring; (void)submit;
    return NULL;
}
static inline void vn_ring_free_command_reply(struct vn_ring *ring, struct vn_ring_submit_command *submit) { (void)ring; (void)submit; }

#endif
