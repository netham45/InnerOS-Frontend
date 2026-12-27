/* Guest-side Venus command streams for tests/venus-descriptor-heap.c, as venus-wire.h: a compute shader that reads 8 of a table's inputs through descriptors, which
 * reach it in descriptor sets or in a descriptor heap. */
#ifndef VENUS_HEAP_WIRE_H
#define VENUS_HEAP_WIRE_H

#include "venus-wire.h"

#define HEAP_WIRE_INPUTS 8u
#define HEAP_WIRE_RESULTS 16384u      /* bytes of results at the start of the data buffer; the inputs follow */
#define HEAP_WIRE_EXTENSIONS 256u

/* vkCreateInstance; then the physical device, a device with descriptor heaps, its queue, command pool and buffers, fence and the shader */
void heap_wire_instance(struct wire *w, const struct wire_ids *ids);
void heap_wire_device(struct wire *w, const struct wire_ids *ids);
/* does the device offer an extension: 1, 0, or -1 for a malformed reply */
void heap_wire_extensions_query(struct wire *w, const struct wire_ids *ids, uint32_t res_id, size_t size);
int heap_wire_extension(const void *reply, size_t size, const char *name);

/* a buffer `id` (for a heap, or for storage), its memory types (wire_buffer_types_reply), and memory for it on the guest pages of resource `pages` */
void heap_wire_buffer(struct wire *w, const struct wire_ids *ids, uint64_t id, uint64_t bytes, int heap);
void heap_wire_types_query(struct wire *w, const struct wire_ids *ids, uint32_t res_id, size_t size, uint64_t buffer);
void heap_wire_memory(struct wire *w, const struct wire_ids *ids, uint64_t buffer, uint64_t memory, uint32_t pages, uint64_t bytes, uint32_t type);
void heap_wire_address_query(struct wire *w, const struct wire_ids *ids, uint32_t res_id, size_t size, uint64_t buffer);
uint64_t heap_wire_address_reply(const void *reply, size_t size);

/* the size of a storage buffer descriptor, and one of `bytes` for `range` bytes at `address` */
void heap_wire_size_query(struct wire *w, const struct wire_ids *ids, uint32_t res_id, size_t size);
uint64_t heap_wire_size_reply(const void *reply, size_t size);
void heap_wire_descriptor_query(struct wire *w, const struct wire_ids *ids, uint32_t res_id, size_t size, uint64_t address, uint64_t range, size_t bytes);
int heap_wire_descriptor_reply(const void *reply, size_t size, void *descriptor, size_t bytes);
/* a descriptor of each kind a game makes, for `address`; the answer lies at `offset` of the reply's resource */
enum { HEAP_WIRE_STORAGE, HEAP_WIRE_UNIFORM, HEAP_WIRE_TEXEL, HEAP_WIRE_NONE, HEAP_WIRE_SAMPLER, HEAP_WIRE_KINDS };
void heap_wire_kind_query(struct wire *w, const struct wire_ids *ids, uint32_t res_id, size_t offset, size_t size, unsigned kind, uint64_t address, size_t bytes);

/* The shader's pipeline over a heap of descriptors `stride` bytes apart (0: the results; the inputs from the one the draw names), and ids->pipeline over
 * descriptor sets, with a pool of `sets` of them. */
void heap_wire_pipelines(struct wire *w, const struct wire_ids *ids, uint64_t heap_pipeline, uint32_t stride, uint32_t sets);
/* `count` sets from id `first`.  table: set i has the inputs 8 i .. 8 i + 7, `stride` bytes apart in `buffer`; else each has the results */
void heap_wire_sets(struct wire *w, const struct wire_ids *ids, uint64_t first, uint32_t count, uint64_t buffer, uint64_t stride, int table);
/* one message: input `input` of the table's sets copied to array element `slot` of `set`, as vkd3d-proton copies a descriptor without heaps */
void heap_wire_copy(struct wire *w, const struct wire_ids *ids, uint64_t table, uint64_t set, uint32_t slot, uint32_t input);
/* a frame of `draws` dispatches, submitted and waited for: draw i with set first + i, or with the heap's descriptors 1 + 8 i .. 8 + 8 i */
void heap_wire_frame_sets(struct wire *w, const struct wire_ids *ids, uint64_t first, uint32_t draws);
void heap_wire_frame_heap(struct wire *w, const struct wire_ids *ids, uint64_t pipeline, uint64_t address, uint64_t bytes, uint64_t reserved, uint32_t draws);

#endif
