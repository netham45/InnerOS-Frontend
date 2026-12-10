/* SPDX-License-Identifier: MIT */
PF_KIND(VIRGL_CONTEXT_RECV, 0x1100, "a=ctx_id; b=render_opcode; c=send_ordinal")
PF_KIND(VIRGL_CONTEXT_DISPATCH, 0x1101, "a=ctx_id; b=render_opcode; c=send_ordinal")
PF_KIND(VIRGL_RING_NOTIFY, 0x1102, "a=ctx_id; b=ring_id; c=send_ordinal")
PF_KIND(VIRGL_RING_PICKUP, 0x1103, "a=ctx_id; b=ring_id; c=batch_head_begin; only paired idle wakes")
PF_KIND(VIRGL_RING_BATCH, 0x1104, "a=ctx_id; b=ring_id; c=(head_begin<<32)|head_end; bytes=(u32)(head_end-head_begin)")
PF_KIND(VIRGL_RING_COPY, 0x1105, "a=ctx_id; b=ring_id; c=(head_begin<<32)|head_end")
PF_KIND(VIRGL_RING_CMD, 0x1106, "a=ctx_id; b=ring_id; c=(head_end<<32)|venus_opcode; inclusive dispatch wall span")
PF_KIND(VIRGL_RING_NESTED_CMD, 0x1107, "a=ctx_id; b=ring_id; c=(parent_head_end<<32)|venus_opcode; included in parent")
PF_KIND(VIRGL_RING_HEAD, 0x1108, "a=ctx_id; b=ring_id; c=last published_head at batch end")
PF_KIND(VIRGL_INLINE_CMD, 0x1109, "a=ctx_id; b=send_ordinal; c=venus_opcode; inclusive dispatch wall span")
PF_KIND(VIRGL_INLINE_NESTED_CMD, 0x110A, "a=ctx_id; b=send_ordinal; c=venus_opcode; included in parent")
PF_KIND(VIRGL_RING_SEQNO_WAIT, 0x110B, "a=ctx_id; b=ring_id; c=target_seqno")
PF_KIND(VIRGL_VQ_SEQNO_WAIT, 0x110C, "a=ctx_id; b=ring_id; c=virtqueue_seqno")
PF_KIND(VIRGL_VQ_SEQNO_PUBLISH, 0x110D, "a=ctx_id; b=ring_id; c=virtqueue_seqno")
PF_KIND(VIRGL_QUEUE_SUBMIT, 0x110E, "a=ctx_id; b=native_queue_handle; c=(venus_opcode<<32)|submit_count; opcode=0 for fence marker")
PF_KIND(VIRGL_QUEUE_LOCK, 0x110F, "a=ctx_id; b=native_queue_handle; c=wait_ns; d-wait_ns is hold_ns")
PF_KIND(VIRGL_FENCE_MARKER, 0x1110, "a=ctx_id; b=queue_timeline_ring; c=fence_seqno; marker submit span")
PF_KIND(VIRGL_FENCE_WAIT, 0x1111, "a=ctx_id; b=queue_timeline_ring; c=fence_seqno; native WaitForFences span")
PF_KIND(VIRGL_FENCE_COMPLETE, 0x1112, "a=ctx_id; b=queue_timeline_ring; c=fence_seqno; successful wait or CPU timeline")
PF_KIND(VIRGL_FENCE_PUBLISH, 0x1113, "a=ctx_id; b=queue_timeline_ring; c=fence_seqno")
PF_KIND(VIRGL_FENCE_WAKE, 0x1114, "a=ctx_id; b=queue_timeline_ring; c=fence_seqno; socket/eventfd write span")
/* Lock classes: 1 state, 2 registry, 3 object, 4 resource, 5 ring list,
 * 6 decoder resource, 7 ring, 8 ring-seqno wait. */
PF_KIND(VIRGL_LOCK, 0x1115, "a=ctx_id; b=lock_class; c=wait_ns; d-wait_ns is hold_ns")
PF_KIND(VIRGL_SHADER_CREATE, 0x1116, "a=ctx_id; b=device_object_id; c=spirv_bytes; native call")
PF_KIND(VIRGL_PIPELINE_CREATE, 0x1117, "a=ctx_id; b=device_object_id; c=(venus_opcode<<32)|pipeline_count; native call")
/* One per occupied (context, class) bucket per window. a=(ctx_id<<32)|class,
 * b=sum_wait_ns, c=sum_hold_ns, t=first acquisition in window, tid=count.
 * Includes the individually retained waits >=200 us. */
PF_KIND(VIRGL_LOCK_SUMMARY, 0x1118, "a=(ctx_id<<32)|lock_class; b=sum_wait_ns; c=sum_hold_ns; tid=acquisitions; includes long waits")
/* One per opcode per window; a=venus_opcode, b=count, c=sum_duration_ns.
 * The corresponding short command spans are omitted from the wire. */
PF_KIND(VIRGL_RING_CMD_SUMMARY, 0x1119, "a=venus_opcode; b=count; c=sum_duration_ns; short commands only")
/* Internal sink input, converted to RING_CMD (>=100 us) or a summary; never on wire. */
PF_KIND(VIRGL_RING_CMD_SHORT, 0x111A, "internal sink input; never emitted")
PF_KIND(VIRGL_RING_NESTED_CMD_SUMMARY, 0x111B, "a=venus_opcode; b=count; c=sum_duration_ns; short nested commands included in parent")
/* Runtime-gated GL import; c is bytes copied by CPU/GL upload (must be 0).
 * Successful aliases carry their pixel footprint in b. */
PF_KIND(VIRGL_VENUS_LINEAR_ALIAS, 0x111C, "a=ctx_id; b=image_bytes; c=upload_bytes=0")
PF_KIND(VIRGL_VENUS_LINEAR_REFUSE, 0x111D, "a=ctx_id; b=image_bytes; c=upload_bytes=0")
PF_KIND(VIRGL_VENUS_UPLOAD_BYTES, 0x111E, "a=ctx_id; b=image_bytes; c=bytes_uploaded; one per source use")
PF_KIND(VIRGL_VENUS_GATE_WAIT, 0x111F, "a=producer_ctx_id; b=result; c=blocked_ns; t0..t1 is per-context native submit admission wait")
PF_KIND(VIRGL_VENUS_READ_LEASE, 0x1120, "a=virgl_ctx; b=image_bytes; c=GL flush error; t0..t1 ends after native GL read submission")
PF_KIND(VIRGL_VENUS_PREFIX_WAIT, 0x1121, "a=producer_ctx_id; b=ring_count; c=blocked_ns; t0..t1 waits for native producer submission prefix")
/* Sample one in 64 lane drains (c=64); includes native worker execution,
 * descriptor publication and ordered ring head commits. */
PF_KIND(VIRGL_LANE_DRAIN, 0x1122, "a=ctx_id; b=ring_id; c=sample_weight=64; t0..t1=lane drain wall")
