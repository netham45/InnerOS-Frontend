#ifndef PS5WL_PS5LOG_FLIGHT_H
#define PS5WL_PS5LOG_FLIGHT_H
/* Persistent flight recorder: every line ps5log emits is also written into ONE preallocated, fixed-size ring file that is overwritten in place, so what
 * the process logged survives a hang or a kill (the 9530 ring and TCP stream do not).
 *
 *   producers (any thread, any ps5log call)  ->  in-memory queue  ->  one recorder thread  ->  pwrite into the ring file, fsync every 2 s
 *
 * Producers never wait on the disk: the queue is bounded, a full queue drops the line and counts it (the count is in the file header and in a
 * 'flight: dropped N' record).  The file is created once (fully written with zeros, so no block allocation and no metadata churn afterwards), never
 * renamed or unlinked, and an existing file of the right size keeps its content: the ring continues across runs.
 *
 * File: [0, 4096) header | [4096, 4096 + RING) ring of records | [.., + 64 KiB) fatal slots (written by ps5log_emergency_write from a signal handler).
 * Record: u16 magic 0xF17E | u16 len | u32 seq | u32 crc32(seq,len,payload) | payload[len]   (little endian; pad records use magic 0xF17F)
 * Decode with tools/flight-decode.py. */
#include <stddef.h>
#include <stdint.h>

#define PS5WL_FLIGHT_DEFAULT_RING (16u * 1024u * 1024u)

/* Opens (creating once) the file and starts the recorder thread; ring_bytes is a multiple of 4096 (0 = default). Returns 0, or -1 with errno
 * (the logger then simply stays off). */
int ps5log_flight_start(const char *path, size_t ring_bytes);
/* Called every ~2 s on the recorder thread (and once per wake); lets the owner run drains that must not depend on the main loop. */
void ps5log_flight_set_tick(void (*tick)(void));
/* Flush (and fsync) as soon as the recorder thread can; never blocks the caller. */
void ps5log_flight_flush_async(void);
/* Test/diagnostic counters. */
uint64_t ps5log_flight_dropped(void);

#endif
