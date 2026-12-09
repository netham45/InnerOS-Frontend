/* Host test of src/guest_log.h: storm limiting, repeat collapsing, echo suppression across the two guest text sources.
 * cc -std=gnu11 -Wall -Wextra -Werror -pthread -Icompositor/src -o build/guest-log compositor/tests/guest-log.c && build/guest-log */
#include "../src/guest_log.h"
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>

static char *out[100000];
static unsigned nout;
static void sink(const char *source, const char *text)
{
    char buf[1024];
    snprintf(buf, sizeof(buf), "%s: %s", source, text);
    out[nout++] = strdup(buf);
}
static unsigned count(const char *needle)
{
    unsigned n = 0;
    for (unsigned i = 0; i < nout; i++) if (strstr(out[i], needle)) n++;
    return n;
}
static void reset(void) { for (unsigned i = 0; i < nout; i++) free(out[i]); nout = 0; }
static void feed(struct guest_log *g, unsigned src, const char *s, uint64_t t) { guest_log_feed(g, src, s, strlen(s), t); }

int main(void)
{
    struct guest_log g;
    /* 1. R20's storm: 1436 identical rsyslog lines in 32 s collapse to one line + one repeat note */
    guest_log_init(&g, sink, "guest-console", "guest-process", 0);
    for (unsigned i = 0; i < 1436; i++)
        feed(&g, 0, "[  694.731423] ps5-lkl rsyslogd[11249]: rsyslogd: file '/var/log/syslog'[7] write error - No space left on device\n", i * 22);
    guest_log_idle(&g, 40000);
    feed(&g, 0, "[  720.000000] ps5-lkl kernel: something else\n", 41000);
    assert(count("No space left") == 2 && count("[repeated 1435 more times]") == 1);
    puts("storm: 1436 identical lines -> 1 line + '[repeated 1435 more times]'");
    reset();

    /* 2. distinct-line flood: the limiter bounds the output (burst 80 + 40/s) and reports the drops */
    guest_log_init(&g, sink, "guest-console", "guest-process", 0);
    for (unsigned i = 0; i < 5000; i++) {
        char line[96];
        snprintf(line, sizeof(line), "[%10u] ps5-lkl noisy[1]: message number %u\n", i, i);
        feed(&g, 0, line, i / 10);                 /* 5000 lines in 0.5 s */
    }
    assert(nout <= GPUD_LOGFWD_BURST + GPUD_LOGFWD_RATE + 4);
    guest_log_idle(&g, 20000);
    assert(count("log lines dropped by the rate limit") >= 1);
    puts("flood: 5000 distinct lines in 0.5 s -> bounded output + drop note");
    reset();

    /* 3. the same line from the kernel ring and the journal follower is printed once (different timestamp prefixes) */
    guest_log_init(&g, sink, "guest-console", "guest-process", 0);
    feed(&g, 0, "[   36.058463] ps5-lkl org_kde_powerdevil[1361]: org.kde.powerdevil: getthreshold failed\n", 1000);
    feed(&g, 1, "Nov 23 12:29:30 ps5-lkl org_kde_powerdevil[1361]: org.kde.powerdevil: getthreshold failed\n", 1100);
    assert(nout == 1 && g.echoes == 1 && strstr(out[0], "guest-console"));
    /* ... but the same text much later is a new event */
    feed(&g, 1, "Nov 23 12:30:30 ps5-lkl org_kde_powerdevil[1361]: org.kde.powerdevil: getthreshold failed\n", 9000);
    assert(nout == 2 && strstr(out[1], "guest-process"));
    /* a line unique to the journal passes */
    feed(&g, 1, "Nov 23 12:30:31 ps5-lkl systemd[1]: Started something.\n", 9100);
    assert(nout == 3);
    puts("echo: kernel-ring line + its journal copy -> printed once; a later repeat and a journal-only line pass");
    reset();

    /* 4. partial lines across reads are joined, not split */
    guest_log_init(&g, sink, "guest-console", "guest-process", 0);
    feed(&g, 0, "[    1.000000] ps5-lkl hello wo", 10);
    assert(nout == 0);
    feed(&g, 0, "rld\n", 20);
    assert(nout == 1 && strstr(out[0], "hello world"));
    puts("partial line joined across two reads");
    reset();

    /* 5. the core's "ps5: " diagnostics survive a storm of ordinary lines (separate priority bucket), the storm itself stays bounded */
    guest_log_init(&g, sink, "guest-console", "guest-process", 0);
    for (unsigned i = 0; i < 5000; i++) {
        char line[96];
        snprintf(line, sizeof(line), "[%10u] ps5-lkl noisy[1]: message number %u\n", i, i);
        feed(&g, 0, line, i / 10);
        if (i % 25 == 0) {
            snprintf(line, sizeof(line), "ps5: prof w=%u busy=1\n", i);
            feed(&g, 0, line, i / 10);
            snprintf(line, sizeof(line), "[   12.000000] ps5: lease: held n=%u\n", i);
            feed(&g, 0, line, i / 10);
        }
    }
    assert(count("ps5: prof w=") == 200 && count("ps5: lease: held") == 200);
    assert(count("noisy[1]") <= GPUD_LOGFWD_BURST + GPUD_LOGFWD_RATE + 4);
    puts("priority: 400 core lines inside a 5000-line storm all forwarded, the storm still bounded");
    reset();
    /* 6. capture-critical telemetry bypasses even an exhausted priority bucket,
     * including repeated identical measurements, without exempting other core lines. */
    guest_log_init(&g, sink, "guest-console", "guest-process", 0);
    for (unsigned i = 0; i < 600; i++) {
        char line[96];
        snprintf(line, sizeof(line), "ps5: prof w=%u busy=1\n", i);
        feed(&g, 0, line, 0);
    }
    feed(&g, 0, "ps5: blkdiag disk=vda write_queue n=1\n", 0);
    feed(&g, 0, "ps5: blkdiag disk=vda write_queue n=1\n", 0);
    feed(&g, 0, "[ 1.000000] ps5: ft blk.qw_wr n=1\n", 0);
    feed(&g, 0, "ps5: gpu SET_SCANOUT rejected check=1\n", 0);
    feed(&g, 0, "ps5: unrelated priority line\n", 0);
    feed(&g, 0, "ps5: gpu ctx create id=2 name=bl4\n", 0);
    feed(&g, 0, "ps5: gpu ctx create id=2 name=bl4\n", 0);
    feed(&g, 0, "ps5: lease: held cpu=3\n", 0);
    feed(&g, 0, "[ 1.001] kernel: SIGBUS at 0x1234\n", 0);
    feed(&g, 0, "ps5: gpu fault ctx=2\n", 0);
    assert(count("blkdiag disk=vda") == 2 && count("ft blk.qw_wr") == 1 &&
           count("SET_SCANOUT rejected") == 1 && !count("unrelated priority line"));
    assert(count("gpu ctx create") == 2 && count("lease: held cpu=3") == 1 &&
           count("SIGBUS at") == 1 && count("gpu fault ctx") == 1);
    assert(g.src[0].prio_tokens_milli == 0);
    reset();
    puts("GUEST_LOG PASS");
    return 0;
}
