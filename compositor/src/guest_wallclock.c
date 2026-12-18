#define _GNU_SOURCE
#include "guest_wallclock.h"

#include <errno.h>
#include <netdb.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/types.h>
#include <netinet/in.h>
#include <time.h>
#include <unistd.h>

#define NSEC 1000000000LL
#define NTP_TO_UNIX 2208988800ULL
#define MAX_TARGETS 12

static int64_t now_ns(void) {
	struct timespec ts;
	clock_gettime(CLOCK_REALTIME, &ts);
	return (int64_t)ts.tv_sec * NSEC + ts.tv_nsec;
}

static void put32(unsigned char *p, uint32_t v) { p[0] = v >> 24; p[1] = v >> 16; p[2] = v >> 8; p[3] = v; }
static uint32_t get32(const unsigned char *p) { return (uint32_t)p[0] << 24 | p[1] << 16 | p[2] << 8 | p[3]; }

static void put_ts(unsigned char *p, int64_t unix_ns) {
	uint64_t sec = (uint64_t)(unix_ns / NSEC) + NTP_TO_UNIX;
	uint64_t frac = (uint64_t)(unix_ns % NSEC) * 4294967296ULL / NSEC;
	put32(p, (uint32_t)sec);
	put32(p + 4, (uint32_t)frac);
}

/* ntp timestamp minus a Unix time, in ns.  The seconds are compared modulo 2^32, so the NTP era (2036) does not matter; the clocks must be within 68 years. */
static int64_t ts_minus(const unsigned char *p, int64_t unix_ns) {
	uint32_t sec = get32(p), frac = get32(p + 4);
	int64_t usec = unix_ns / NSEC, unsec = unix_ns % NSEC;
	int32_t ds = (int32_t)(sec - (uint32_t)((uint64_t)usec + NTP_TO_UNIX));
	int64_t fns = (int64_t)((uint64_t)frac * NSEC >> 32);
	return (int64_t)ds * NSEC + fns - unsec;
}

void gwc_make_request(unsigned char pkt[GWC_PKT], int64_t t1_unix_ns) {
	memset(pkt, 0, GWC_PKT);
	pkt[0] = 0x23;			/* leap 0, version 4, mode 3 (client) */
	put_ts(pkt + 40, t1_unix_ns);	/* transmit: echoed back as the reply's origin */
}

int gwc_parse_reply(const unsigned char req[GWC_PKT], const unsigned char rep[GWC_PKT], int64_t t4_unix_ns, int64_t *offset_ns) {
	if ((rep[0] & 7) != 4 || (rep[0] >> 6) == 3) return 0;		/* mode server, leap not "unsynchronised" */
	if (rep[1] < 1 || rep[1] > 15) return 0;			/* stratum 0 is a kiss-o'-death, 16 unsynchronised */
	if (memcmp(rep + 24, req + 40, 8) != 0) return 0;		/* origin must be what we sent */
	if (get32(rep + 32) == 0 || get32(rep + 40) == 0) return 0;
	/* ((t2 - t1) + (t3 - t4)) / 2; t1 is the request's own stamp, so t2 - t1 is a difference of two NTP stamps (modulo 2^32 s), t3 - t4 is against the local Unix clock */
	int64_t d21 = (int64_t)(int32_t)(get32(rep + 32) - get32(req + 40)) * NSEC +
		(int64_t)((uint64_t)get32(rep + 36) * NSEC >> 32) - (int64_t)((uint64_t)get32(req + 44) * NSEC >> 32);
	int64_t d34 = ts_minus(rep + 40, t4_unix_ns);
	*offset_ns = (d21 + d34) / 2;
	return 1;
}

static int cmp64(const void *a, const void *b) {
	int64_t x = *(const int64_t *)a, y = *(const int64_t *)b;
	return x < y ? -1 : x > y;
}

int gwc_sntp_offset(const char *const *hosts, int nhosts, const char *port, int timeout_ms, int64_t *offset_ns, unsigned *answered) {
	struct sockaddr_in to[MAX_TARGETS];
	unsigned char req[MAX_TARGETS][GWC_PKT];
	int nt = 0;
	if (answered) *answered = 0;
	for (int i = 0; i < nhosts && nt < MAX_TARGETS; i++) {
		struct addrinfo hint = { .ai_family = AF_INET, .ai_socktype = SOCK_DGRAM }, *res = NULL;
		char name[256];
		const char *pt = port, *colon = strrchr(hosts[i], ':');	/* "host:port" overrides the default port (the test's servers) */
		size_t len = colon ? (size_t)(colon - hosts[i]) : strlen(hosts[i]);
		if (len >= sizeof(name)) continue;
		memcpy(name, hosts[i], len);
		name[len] = 0;
		if (colon) pt = colon + 1;
		if (getaddrinfo(name, pt, &hint, &res) != 0 || !res) continue;
		memcpy(&to[nt], res->ai_addr, sizeof(to[nt]));
		freeaddrinfo(res);
		nt++;
	}
	if (!nt) return 0;
	int fd = socket(AF_INET, SOCK_DGRAM, 0);
	if (fd < 0) return 0;
	for (int i = 0; i < nt; i++) {
		/* a distinct transmit stamp per target, so a reply names the target it answers */
		gwc_make_request(req[i], now_ns() + i);
		(void)sendto(fd, req[i], GWC_PKT, 0, (struct sockaddr *)&to[i], sizeof(to[i]));
	}
	int64_t offs[MAX_TARGETS];
	int got[MAX_TARGETS] = { 0 }, n = 0;
	const int64_t deadline = now_ns() + (int64_t)timeout_ms * 1000000;
	while (n < nt && n < 3) {
		int64_t left = (deadline - now_ns()) / 1000000;
		if (left <= 0) break;
		struct pollfd p = { .fd = fd, .events = POLLIN };
		int r = poll(&p, 1, (int)left);
		if (r < 0 && errno == EINTR) continue;
		if (r <= 0) break;
		unsigned char rep[128];
		ssize_t len = recv(fd, rep, sizeof(rep), 0);
		const int64_t t4 = now_ns();
		if (len < GWC_PKT) continue;
		for (int i = 0; i < nt; i++) {
			int64_t o;
			if (got[i] || !gwc_parse_reply(req[i], rep, t4, &o)) continue;
			got[i] = 1;
			offs[n++] = o;
			break;
		}
	}
	close(fd);
	if (answered) *answered = (unsigned)n;
	if (!n) return 0;
	qsort(offs, (size_t)n, sizeof(offs[0]), cmp64);
	const int64_t med = offs[n / 2];
	int agree = 0;
	for (int i = 0; i < n; i++)
		if (offs[i] - med < NSEC && med - offs[i] < NSEC) agree++;
	if (n >= 2 && agree < 2) return 0;
	*offset_ns = med;
	return agree;
}

size_t gwc_build_argv(char *buf, size_t cap, int64_t target_unix_ns) {
	char script[512];
	const long long sec = target_unix_ns / 1000000000LL, ns = target_unix_ns % 1000000000LL;
	int n = snprintf(script, sizeof(script),
		"d=$(( $(date +%%s) - %lld )); "
		"if [ \"$d\" -ge -2 ] && [ \"$d\" -le 2 ]; then printf 'guest-clock: already within 2 s of NTP\\n'; else "
		"date -u -s @%lld.%09lld >/dev/null && "
		"printf 'guest-clock: was %%s s off, set to @%lld.%09lld from NTP before the guest network is up\\n' \"$d\"; fi",
		sec, sec, ns, sec, ns);
	if (n <= 0 || (size_t)n >= sizeof(script)) return 0;
	static const char head[] = "/bin/sh\0-c\0";
	if (cap < sizeof(head) - 1 + (size_t)n + 1) return 0;
	memcpy(buf, head, sizeof(head) - 1);
	memcpy(buf + sizeof(head) - 1, script, (size_t)n + 1);
	return sizeof(head) - 1 + (size_t)n + 1;
}
