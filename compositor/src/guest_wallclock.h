/* The guest's wall clock at boot.
 *
 * The guest has no RTC: LKL's read_persistent_clock64() is the PS5 kernel's nanotime(), and that clock is not the real time (the console here runs 48 min 21 s
 * fast, the same on every boot).  The guest therefore boots with a wrong wall clock and systemd-timesyncd steps it back 30-40 s later, in the middle of the
 * Steam start (the journal of three consecutive boots: wall clock 13:51:11 at uptime 0, 13:02:50 after the step).  Steam sees its own files and its
 * last-update stamp move in time.
 *
 * The compositor asks NTP itself, from the PS5, while the guest boots: gwc_sntp_offset() returns (true time - PS5 clock).  gwc_build_argv() builds the
 * guest command that sets the guest's clock to the corrected time; the compositor runs it as soon as the guest is up, seconds into the boot and before the
 * network or timesyncd exist.  timesyncd then finds an offset of milliseconds and does not step. */
#ifndef PS5WL_GUEST_WALLCLOCK_H
#define PS5WL_GUEST_WALLCLOCK_H

#include <stddef.h>
#include <stdint.h>

/* An offset below this is left to timesyncd (a step would only add noise). */
#define GWC_MIN_STEP_NS (2000000000LL)

/* Ask every host (name or numeric IPv4, optionally "host:port"; `port` is the default, e.g. "123") once, in parallel, over one UDP socket; wait up to timeout_ms.  Returns the number of
 * servers that agree (within 1 s of the median) and stores the median offset (server time minus local CLOCK_REALTIME, ns); 0 when none answered, or when
 * two or more answered and no two agree.  *answered gets the number of valid replies.  Blocks in getaddrinfo: call it from a thread. */
int gwc_sntp_offset(const char *const *hosts, int nhosts, const char *port, int timeout_ms, int64_t *offset_ns, unsigned *answered);

/* The argv_buf of `/bin/sh -c <script>` for LKL_CTL_SPAWN (three NUL terminated strings): the guest sets its CLOCK_REALTIME to target_unix_ns unless it is already within 2 s of it (the core now boots the guest on the PS5 network clock).  An absolute time, so a
 * second run (a compositor that re-attaches to a guest whose clock timesyncd already corrected) does not add the offset twice.  Returns the length (the strings with
 * their NULs), 0 when buf is too small. */
size_t gwc_build_argv(char *buf, size_t cap, int64_t target_unix_ns);

/* The wire format, exposed for the test: fill a client request; decode a reply to the offset against the client's send and receive clocks (ns since the
 * Unix epoch).  Returns 0 when the reply is not an answer to this request (mode, stratum, leap, origin timestamp). */
#define GWC_PKT 48
void gwc_make_request(unsigned char pkt[GWC_PKT], int64_t t1_unix_ns);
int gwc_parse_reply(const unsigned char req[GWC_PKT], const unsigned char rep[GWC_PKT], int64_t t4_unix_ns, int64_t *offset_ns);

#endif
