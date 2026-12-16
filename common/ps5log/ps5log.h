#ifndef PS5WL_PS5LOG_H
#define PS5WL_PS5LOG_H

#include <stdint.h>
#include <stddef.h>

/*
 * One server per process; lifetime ends at process exit. port == 0 requests
 * an ephemeral OS-selected port. Listens on INADDR_ANY, retains 1024 lines of
 * up to 1024 bytes and serves up to 16 clients. A new client replays at most
 * the last 256 lines. A slow client overtaken by ring wrap stays connected,
 * skips to the oldest retained line and is told what it lost; logging never
 * waits on network clients. Returns 0, or -1 with errno.
 */
int ps5log_init(const char *name, uint16_t port);
/* Diagnostic installers may wait for a TCP subscriber before dangerous
 * startup steps. Returns 0 once a client is accepted, or -1/ETIMEDOUT. */
int ps5log_wait_client(unsigned timeout_ms);
/*
 * Thread safe, mirrors to stderr. Formats up to 4095 message bytes; every
 * physical line gets a monotonic-ms/name prefix. Oversized lines split across
 * ring entries. Before-init calls retain backlog under the default "ps5wl".
 */
void ps5log(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
/* One bounded PF line (a record or a packed "pfb" batch, up to 959 bytes):
 * returns zero instead of buffering when the PC is absent or any TCP subscriber
 * has fallen behind. Metadata uses ps5log(). */
int ps5log_pf(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
/* Keep the process alive for ms, allowing late clients to pull its backlog. */
void ps5log_flush_wait(int ms);
/* Fatal-path best effort: no locks, allocation or formatting; connected sockets
 * are nonblocking. May be called from a signal handler. Mirrors to stderr. */
void ps5log_emergency_write(const char *message, size_t length);

/* Request a nonblocking periodic diagnostic tick on the TCP server thread,
 * independent of the compositor event loop. */
void ps5log_set_tick(void (*tick)(void));

/* Whole unsent lines skipped by relay clients that fell more than one ring
 * (1024 lines) behind. Such a client keeps its connection, is sent a
 * "ps5log: client lapped, lost N lines (pf P other O) from_ms=A to_ms=B" line
 * (A..B: monotonic ms stamps of the first and last lost line) and then the
 * oldest retained line. */
unsigned long long ps5log_relay_lost_lines(void);
/* Lines ever produced into the ring (all producers, including lines no client has read yet). Relaxed load, no lock: readable from the watchdog
 * and the beacon while a thread holds the ring lock. Differences between beacons give the production rate; a lap is a rate above 1024 per reader window. */
uint64_t ps5log_ring_head(void);

/* Lines a producer may add now without lapping the slowest connected client,
 * after a reserve kept for ordinary ps5log()/ps5log_pf() traffic. A producer
 * that can hold its data (the core follower) forwards at most this many lines
 * and keeps the rest. With no client connected the ring is free. */
unsigned ps5log_room(void);
/* Wait until ps5log_room() >= lines or timeout_ms passes; returns the room. */
unsigned ps5log_wait_room(unsigned lines, unsigned timeout_ms);

/* Make descriptor 2 an in-process, non-blocking pipe that a detached thread drains and discards, counting what it saw: nothing in this
 * process can block on, or pour into, whatever descriptor 2 was (on the console nothing reads it; Mesa/RADV and the stderr mirror of
 * ps5log() write there).  A writer that finds the pipe full loses its bytes instead of waiting.  `was` (may be NULL) receives one word
 * describing the old descriptor 2 ("char rdev=0x..", "socket", "fifo", "file", "closed", ...).  0, or -1 with errno (fd 2 unchanged). */
int ps5log_drain_stderr(char *was, size_t was_size);
/* What the drain discarded so far: bytes, newline-terminated lines, and the latest complete line (NUL-terminated, cut to last_size - 1). */
void ps5log_stderr_stats(uint64_t *bytes, uint64_t *lines, char *last, size_t last_size);
/* The same two totals without taking the drain's lock (no copy of the last line): for the beacon. */
void ps5log_stderr_counts(uint64_t *bytes, uint64_t *lines);
#endif
