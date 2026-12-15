#ifndef PS5WL_VENUS_LANES_H
#define PS5WL_VENUS_LANES_H

#include <stdbool.h>
#include <stddef.h>
#include <stdatomic.h>
#include <stdint.h>

/* One dispatcher builds a wave, native workers only execute its immutable
 * records, and the dispatcher commits metadata and publishes head in order.
 * A wave never owns guest pointers or shares a decoder/encoder with a worker.
 */
struct venus_lanes;
typedef void (*venus_lane_call)(void *record);
typedef void (*venus_lane_head)(void *ring, uint32_t head);
typedef bool (*venus_lane_commit)(void *record, bool publish);

enum venus_lane_family { VENUS_LANE_COMMAND, VENUS_LANE_DESCRIPTOR };

struct venus_lanes *venus_lanes_create(bool parallel, const atomic_bool *running);
void venus_lanes_destroy(struct venus_lanes *q);

/* Keys are live pool identities retained by the caller through drain. A wave
 * has one worker per family; operations on one pool remain FIFO. A descriptor
 * mutation orders after earlier command work. Unknown command uses wait for
 * all earlier mutations; explicit set reads wait only for those set identities.
 */
void *venus_lanes_record(struct venus_lanes *q, enum venus_lane_family family,
                        const void *pool, bool exclusive, size_t size,
                        venus_lane_call run, venus_lane_commit commit);
/* An allocation changes the ID namespace until its queued commit publishes. */
void venus_lanes_mark_changing_ids(struct venus_lanes *q);
void venus_lanes_order_descriptor_mutation(struct venus_lanes *q, void *record);
/* Call after recording the matching job. Keys are native descriptor set
 * handles; zero denotes VK_NULL_HANDLE. Exclusive resets and unindexed
 * mutations remain barriers. */
void venus_lanes_note_descriptor_sets(struct venus_lanes *q, void *record,
                                      const uint64_t *keys, unsigned count);
void venus_lanes_depend_on_sets(struct venus_lanes *q, void *record,
                               const uint64_t *keys, unsigned count);
/* The native slot belongs to an allocation job in this wave. Consumers must
 * wait for its ordered commit, then load the now-published native handle.
 * An exclusive reset or an overflowed pending-ID table requires a bind drain. */
void venus_lanes_note_allocation(struct venus_lanes *q, void *record,
                                 uint64_t id, const void *native);
bool venus_lanes_pending_unknown(const struct venus_lanes *q);
bool venus_lanes_pending_set(struct venus_lanes *q, uint64_t id,
                             const void **native, unsigned *lane, unsigned *ticket);
void venus_lanes_depend_on_allocation(struct venus_lanes *q, void *record,
                                      unsigned lane, unsigned ticket);
bool venus_lanes_seal(struct venus_lanes *q, uint32_t head);
bool venus_lanes_drain(struct venus_lanes *q, void *ring, venus_lane_head publish);
bool venus_lanes_pending(const struct venus_lanes *q);
bool venus_lanes_changing_ids(const struct venus_lanes *q);

enum { VENUS_HEAD_LAG_BINS = 16 };
struct venus_lane_stats {
    uint64_t waves, wide, jobs, wide_jobs, head_max_ns;
    unsigned max_jobs, head_lag[VENUS_HEAD_LAG_BINS];
};
struct venus_lane_stats venus_lanes_collect(struct venus_lanes *q);
unsigned venus_lane_mode(uint32_t context);
void venus_lane_report(uint32_t context, uint64_t ring, unsigned mode,
                       const struct venus_lane_stats *stats);

#endif
