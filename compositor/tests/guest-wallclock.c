/* The guest wall-clock step (src/guest_wallclock.c): the SNTP client against fake servers on the loopback (a clock that runs fast, two that agree and a
 * liar, two that disagree, a spoofed origin, a kiss-o'-death, silence), the wire format, and the guest command run under /bin/sh with a stub `date`. */
#define _GNU_SOURCE
#include "../src/guest_wallclock.h"
#include <arpa/inet.h>
#include <assert.h>
#include <netinet/in.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#define NSEC 1000000000LL
#define NTP_TO_UNIX 2208988800ULL

enum { SERVE = 0, SPOOF = 1, KOD = 2, SILENT = 3 };
struct srv { int fd, mode; int64_t ahead_ns; unsigned short port; pthread_t th; volatile int stop; };

static int64_t now_ns(void) { struct timespec t; clock_gettime(CLOCK_REALTIME, &t); return (int64_t)t.tv_sec * NSEC + t.tv_nsec; }
static void put_ts(unsigned char *p, int64_t unix_ns) {
	uint64_t s = (uint64_t)(unix_ns / NSEC) + NTP_TO_UNIX, f = (uint64_t)(unix_ns % NSEC) * 4294967296ULL / NSEC;
	for (int i = 0; i < 4; i++) { p[i] = s >> (24 - 8 * i); p[4 + i] = f >> (24 - 8 * i); }
}

static void *serve(void *arg) {
	struct srv *s = arg;
	while (!s->stop) {
		unsigned char q[128], r[48] = { 0 };
		struct sockaddr_in from; socklen_t fl = sizeof(from);
		ssize_t n = recvfrom(s->fd, q, sizeof(q), 0, (struct sockaddr *)&from, &fl);
		if (n < 48 || s->stop) continue;
		if (s->mode == SILENT) continue;
		r[0] = 0x24; r[1] = s->mode == KOD ? 0 : 2;
		memcpy(r + 24, q + 40, 8);
		if (s->mode == SPOOF) r[24] ^= 0xff;
		put_ts(r + 32, now_ns() + s->ahead_ns);
		put_ts(r + 40, now_ns() + s->ahead_ns);
		sendto(s->fd, r, 48, 0, (struct sockaddr *)&from, fl);
	}
	return NULL;
}

static void start(struct srv *s, int mode, int64_t ahead_ns) {
	struct sockaddr_in a = { .sin_family = AF_INET, .sin_addr.s_addr = htonl(INADDR_LOOPBACK) };
	socklen_t l = sizeof(a);
	s->fd = socket(AF_INET, SOCK_DGRAM, 0);
	assert(s->fd >= 0 && bind(s->fd, (struct sockaddr *)&a, sizeof(a)) == 0 && getsockname(s->fd, (struct sockaddr *)&a, &l) == 0);
	s->port = ntohs(a.sin_port); s->mode = mode; s->ahead_ns = ahead_ns; s->stop = 0;
	assert(pthread_create(&s->th, NULL, serve, s) == 0);
}
static void stop(struct srv *s) {
	s->stop = 1;
	unsigned char b[48] = { 0 };
	struct sockaddr_in a = { .sin_family = AF_INET, .sin_port = htons(s->port), .sin_addr.s_addr = htonl(INADDR_LOOPBACK) };
	sendto(s->fd, b, 48, 0, (struct sockaddr *)&a, sizeof(a));
	pthread_join(s->th, NULL);
	close(s->fd);
}
static void name(char *out, const struct srv *s) { sprintf(out, "127.0.0.1:%u", s->port); }
static int64_t absl(int64_t v) { return v < 0 ? -v : v; }

int main(void) {
	char h[4][32];
	const char *hosts[4];
	int64_t off = 0;
	unsigned got = 0;
	const int64_t fast = 2901LL * NSEC + 340000000LL;		/* the console: 48 min 21.34 s fast ... */
	struct srv a, b, c;

	/* one server, a clock 48 min 21 s ahead of this one: the offset is that, whichever way (the PS5 is behind the server by -fast) */
	start(&a, SERVE, -fast); name(h[0], &a); hosts[0] = h[0];
	assert(gwc_sntp_offset(hosts, 1, "123", 1000, &off, &got) == 1 && got == 1);
	assert(absl(off + fast) < 50000000);
	/* the server is ahead: positive offset */
	a.ahead_ns = 5400LL * NSEC;
	assert(gwc_sntp_offset(hosts, 1, "123", 1000, &off, &got) == 1 && absl(off - 5400LL * NSEC) < 50000000);

	/* two that agree and a liar an hour away: the median, two agreeing */
	start(&b, SERVE, 5400LL * NSEC + 20000000); start(&c, SERVE, 3600LL * NSEC);
	name(h[1], &b); name(h[2], &c); hosts[1] = h[1]; hosts[2] = h[2];
	assert(gwc_sntp_offset(hosts, 3, "123", 1000, &off, &got) == 2 && got == 3 && absl(off - 5400LL * NSEC) < 100000000);
	/* two that disagree: no answer */
	assert(gwc_sntp_offset(hosts + 1, 2, "123", 1000, &off, &got) == 0 && got == 2);
	stop(&b); stop(&c);

	/* a reply for another request (wrong origin), a kiss-o'-death, and silence are not answers; a good server beside them still is */
	start(&b, SPOOF, 0); start(&c, KOD, 0);
	name(h[1], &b); name(h[2], &c); hosts[1] = h[1]; hosts[2] = h[2];
	assert(gwc_sntp_offset(hosts + 1, 2, "123", 400, &off, &got) == 0 && got == 0);
	assert(gwc_sntp_offset(hosts, 3, "123", 1000, &off, &got) == 1 && got == 1 && absl(off - 5400LL * NSEC) < 50000000);
	stop(&b); stop(&c);
	start(&b, SILENT, 0); name(h[1], &b); hosts[1] = h[1];
	time_t t0 = time(NULL);
	assert(gwc_sntp_offset(hosts + 1, 1, "123", 600, &off, &got) == 0 && got == 0 && time(NULL) - t0 <= 2);
	stop(&b); stop(&a);

	/* the wire format: a reply is matched against its request, and the offset is exact for a symmetric path */
	unsigned char rq[48], rp[48] = { 0 };
	const int64_t t1 = 1797602887LL * NSEC + 250000000;
	gwc_make_request(rq, t1);
	assert(rq[0] == 0x23);
	rp[0] = 0x24; rp[1] = 1; memcpy(rp + 24, rq + 40, 8);
	put_ts(rp + 32, t1 - 2901LL * NSEC + 100000000);		/* the server is 2901 s behind, 100 ms of path each way */
	put_ts(rp + 40, t1 - 2901LL * NSEC + 100000000);
	assert(gwc_parse_reply(rq, rp, t1 + 200000000, &off) == 1 && absl(off + 2901LL * NSEC) < 2);
	rp[1] = 16; assert(!gwc_parse_reply(rq, rp, t1, &off));
	rp[1] = 1; rp[0] = 0xe4; assert(!gwc_parse_reply(rq, rp, t1, &off));		/* leap 3: unsynchronised */
	rp[0] = 0x23; assert(!gwc_parse_reply(rq, rp, t1, &off));			/* a client packet is not an answer */
	/* the NTP era wrap (2036): seconds are compared modulo 2^32 */
	const int64_t t36 = (int64_t)(4294967296ULL - NTP_TO_UNIX + 1000) * NSEC;
	gwc_make_request(rq, t36);
	memset(rp, 0, sizeof(rp)); rp[0] = 0x24; rp[1] = 2; memcpy(rp + 24, rq + 40, 8);
	put_ts(rp + 32, t36 + 7 * NSEC); put_ts(rp + 40, t36 + 7 * NSEC);
	assert(gwc_parse_reply(rq, rp, t36, &off) == 1 && absl(off - 7 * NSEC) < 2);

	/* the guest command, run with a stub `date` that records the set */
	char dir[] = "/tmp/gwcXXXXXX";
	assert(mkdtemp(dir));
	char path[256], cmd[512];
	snprintf(path, sizeof(path), "%s/date", dir);
	FILE *f = fopen(path, "w");
	fprintf(f, "#!/bin/sh\ncase \"$1\" in +%%s) echo $GWC_NOW;; -u) shift; shift; echo \"$1\" > %s/set;; esac\n", dir);
	fclose(f);
	chmod(path, 0755);
	char argv[1024];
	size_t n = gwc_build_argv(argv, sizeof(argv), 1797599985500000000LL);
	assert(n > 20 && !strcmp(argv, "/bin/sh") && !strcmp(argv + 8, "-c"));
	char *script = argv + 11;
	char *full = malloc(strlen(script) + 256);
	sprintf(full, "PATH=%s:$PATH; export PATH; %s", dir, script);
	char runner[8192];
	/* the script contains single quotes (printf's format): write it to a file instead of quoting it */
	snprintf(path, sizeof(path), "%s/run.sh", dir);
	f = fopen(path, "w"); fputs(full, f); fclose(f);
	snprintf(runner, sizeof(runner), "GWC_NOW=1797602887 /bin/sh %s > %s/out", path, dir);		/* the guest is 2901.5 s ahead: stepped */
	assert(system(runner) == 0);
	char buf[256] = { 0 };
	snprintf(path, sizeof(path), "%s/set", dir);
	f = fopen(path, "r"); assert(f && fgets(buf, sizeof(buf), f)); fclose(f);
	assert(!strcmp(buf, "@1797599985.500000000\n"));
	snprintf(path, sizeof(path), "%s/out", dir);
	f = fopen(path, "r"); assert(f && fgets(buf, sizeof(buf), f)); fclose(f);
	assert(strstr(buf, "guest-clock: was 2902 s off, set to @1797599985.500000000"));
	/* a guest already within 2 s (the core booted it on the network clock): no step */
	snprintf(path, sizeof(path), "%s/set", dir);
	unlink(path);
	snprintf(runner, sizeof(runner), "GWC_NOW=1797599986 /bin/sh %s/run.sh > %s/out", dir, dir);
	assert(system(runner) == 0);
	assert(access(path, F_OK) != 0);
	snprintf(path, sizeof(path), "%s/out", dir);
	f = fopen(path, "r"); assert(f && fgets(buf, sizeof(buf), f)); fclose(f);
	assert(strstr(buf, "already within 2 s of NTP"));
	assert(gwc_build_argv(argv, 16, 1) == 0);
	snprintf(cmd, sizeof(cmd), "rm -rf %s", dir);
	assert(system(cmd) == 0);
	free(full);
	puts("guest-wallclock: PASS");
	return 0;
}
