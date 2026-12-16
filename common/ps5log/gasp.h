#ifndef PS5WL_GASP_H
#define PS5WL_GASP_H

#include <stdint.h>

/*
 * Last-gasp channel: small UDP datagrams from the console to the collector PC, sent the moment a sampler produces them.
 *
 * Why it exists (collect-pf95b, the pf104 death): the main log stream is one TCP connection behind a ring that a pf window dump fills at
 * 100-250 KB/s for 2-3 s after every window, and it ends at whatever the socket had accepted when the console stopped.  The 9530 stream ended
 * 180 ms BEFORE the loader mirror's last line, mid-way through a window dump, so the layers' final state was never visible.  A datagram sent
 * by a thread that does nothing else is on the wire within microseconds and cannot queue behind a dump; the last datagram the PC holds
 * is the console's state a few ms before it stopped.
 *
 * Protocol: the PC (ps5/pf/collect-session.py) sends `gasp-hello` to UDP port PS5GASP_PORT on the console about once a second; the console
 * remembers the sender for PS5GASP_PEER_MS and sends every datagram to every live peer.  Nothing is sent without a peer, nothing is stored,
 * nothing ever blocks (nonblocking socket; a full socket buffer drops the datagram).  Each datagram is one text line:
 *   gasp src=<source> k=<global sequence> up=<CLOCK_MONOTONIC ms> <text>
 * so a gap in k is a lost datagram and `up` orders datagrams of different sources.
 */
#ifndef PS5GASP_PORT
#define PS5GASP_PORT 9535
#endif
#ifndef PS5GASP_PEER_MS
#define PS5GASP_PEER_MS 10000u      /* a peer that stops saying hello is dropped after this long */
#endif
#define PS5GASP_MAX_PEERS 4
#define PS5GASP_LINE_MAX 1200       /* one datagram; longer text is cut */

typedef void (*ps5gasp_source_fn)(void *ctx);

/* Bind the UDP socket (INADDR_ANY:port; 0 picks a free port, see ps5gasp_port) and mark the channel live.  Idempotent.  0, or -1 with errno. */
int ps5gasp_start(uint16_t port);
/* The bound port (0 before a successful start). */
uint16_t ps5gasp_port(void);
/* Run fn(ctx) on a thread of its own every period_ms (>= 1) until the process ends.  fn calls ps5gasp_send.  Source threads never share a
 * blocking call, so a sampler that hangs (a sensor read) silences only itself.  0, or an errno. */
int ps5gasp_add_source(const char *name, unsigned period_ms, ps5gasp_source_fn fn, void *ctx);
/* Send one datagram `gasp src=<src> k=.. up=.. <text>` to every live peer.  Returns the datagram length (0: no live peer, nothing sent), or -1. */
int ps5gasp_send(const char *src, const char *fmt, ...) __attribute__((format(printf, 2, 3)));

/* Counters, for the stats line and the tests: datagrams handed to the socket, datagrams dropped (socket full or error), hellos seen, live peers. */
struct ps5gasp_stats {
    uint64_t sent, dropped, hellos;
    unsigned peers;
};
void ps5gasp_stats(struct ps5gasp_stats *out);

#endif
