/* Unit + fd-capture test of the default-off stderr forwarder (vtest/gpud_logfwd.h).
 * cc -std=gnu11 -Wall -Wextra -Werror -pthread -Igpu-server/vtest -o build/gpud/gpud-logfwd \
 *    gpu-server/tests/gpud-logfwd.c && build/gpud/gpud-logfwd
 * Mutation: change GPUD_LOGFWD_RATE/BURST to huge values (no limit) or drop the strcmp dedupe in
 * gpud_logfwd_line() and the matching asserts below must fire. */
#include "gpud_logfwd.h"
#include <assert.h>
#include <fcntl.h>
#include <stdlib.h>
#include <sys/stat.h>

#define MAXL 20000
static char *lines[MAXL];
static unsigned nlines;
static pthread_mutex_t mu = PTHREAD_MUTEX_INITIALIZER;
static void collect(void *ctx, const char *text)
{
    (void)ctx;
    pthread_mutex_lock(&mu);
    if (nlines < MAXL) lines[nlines++] = strdup(text);
    pthread_mutex_unlock(&mu);
}
static void reset(void)
{
    pthread_mutex_lock(&mu);
    for (unsigned i = 0; i < nlines; i++) free(lines[i]);
    nlines = 0;
    pthread_mutex_unlock(&mu);
}
static unsigned count_containing(const char *s)
{
    unsigned n = 0;
    pthread_mutex_lock(&mu);
    for (unsigned i = 0; i < nlines; i++) if (strstr(lines[i], s)) n++;
    pthread_mutex_unlock(&mu);
    return n;
}

static void feed_lines(struct gpud_logfwd *f, unsigned n, uint64_t t_ms, const char *fmt)
{
    char buf[128];
    for (unsigned i = 0; i < n; i++) {
        int k = snprintf(buf, sizeof(buf), fmt, i);
        buf[k++] = '\n';
        gpud_logfwd_feed(f, buf, (size_t)k, t_ms);
    }
}

int main(void)
{
    struct gpud_logfwd f;

    /* 0. ps5log's own "[<ms> ms] app: text" echo on fd 2 is never forwarded (it fed the forwarder back into itself) */
    gpud_logfwd_init(&f, collect, NULL, 0);
    {
        const char *in = "[784160 ms] ps5wl-compositor: gpud stderr: x\n[1 ms] a: b\nreal [12 ms] message\n[abc ms] kept\n[5 ms]nokeep\n";
        gpud_logfwd_feed(&f, in, strlen(in), 0);
        gpud_logfwd_flush(&f, 0);
    }
    assert(nlines == 3 && !strcmp(lines[0], "real [12 ms] message") && !strcmp(lines[1], "[abc ms] kept") && !strcmp(lines[2], "[5 ms]nokeep"));
    reset();

    /* 1. under the limit every line goes through, in order */
    gpud_logfwd_init(&f, collect, NULL, 0);
    feed_lines(&f, 30, 0, "zink: line %u");
    gpud_logfwd_flush(&f, 0);
    assert(nlines == 30 && !strcmp(lines[0], "zink: line 0") && !strcmp(lines[29], "zink: line 29"));
    reset();

    /* 2. a storm at t=0: exactly the burst passes, the rest is counted, and one note reports the drops */
    gpud_logfwd_init(&f, collect, NULL, 0);
    feed_lines(&f, 5000, 0, "shader error %u");
    assert(f.emitted == GPUD_LOGFWD_BURST && f.dropped == 5000 - GPUD_LOGFWD_BURST);
    gpud_logfwd_flush(&f, 10000); /* ten quiet seconds later */
    assert(count_containing("log lines dropped by the rate limit") == 1);
    assert(f.total_dropped == 5000 - GPUD_LOGFWD_BURST && f.dropped == 0);
    reset();

    /* 3. sustained 1000 distinct lines/s for 10 s: output stays within burst + rate*seconds */
    gpud_logfwd_init(&f, collect, NULL, 0);
    for (unsigned ms = 0; ms < 10000; ms++) {
        char one[64];
        int k = snprintf(one, sizeof(one), "storm %u\n", ms);
        gpud_logfwd_feed(&f, one, (size_t)k, ms);
    }
    gpud_logfwd_flush(&f, 10000);
    assert(f.emitted <= GPUD_LOGFWD_BURST + GPUD_LOGFWD_RATE * 10u + 2u);
    assert(f.emitted >= GPUD_LOGFWD_RATE * 9u);            /* and it does not starve either */
    assert(f.emitted + f.total_dropped >= 9900);           /* nothing is silently lost: emitted or counted */
    reset();

    /* 4. identical lines are collapsed: one line, then one "repeated" report */
    gpud_logfwd_init(&f, collect, NULL, 0);
    for (unsigned i = 0; i < 1000; i++) gpud_logfwd_feed(&f, "ZINK: failed to compile shader\n", 31, 0);
    gpud_logfwd_flush(&f, 0);
    assert(nlines == 2 && !strcmp(lines[0], "ZINK: failed to compile shader") &&
           strstr(lines[1], "[repeated 999 more times]") && f.dropped == 0);
    reset();
    gpud_logfwd_init(&f, collect, NULL, 0);
    gpud_logfwd_feed(&f, "a\na\nb\n", 6, 0);
    gpud_logfwd_flush(&f, 0);
    assert(nlines == 3 && strstr(lines[1], "repeated 1 more") && !strcmp(lines[2], "b"));
    reset();

    /* 5. long lines are cut and marked; partial lines join across reads; CR and control bytes are sanitized */
    gpud_logfwd_init(&f, collect, NULL, 0);
    char *big = malloc(5000);
    memset(big, 'x', 4999);
    big[4999] = '\n';
    gpud_logfwd_feed(&f, big, 5000, 0);
    free(big);
    assert(nlines == 1 && strlen(lines[0]) == GPUD_LOGFWD_LINE && !strcmp(lines[0] + GPUD_LOGFWD_LINE - 3, "..."));
    reset();
    gpud_logfwd_init(&f, collect, NULL, 0);
    gpud_logfwd_feed(&f, "par", 3, 0);
    assert(nlines == 0);
    gpud_logfwd_feed(&f, "tial\r\n\x01ok\x1b\n\n", 12, 0);
    assert(nlines == 2 && !strcmp(lines[0], "partial") && !strcmp(lines[1], "?ok?"));
    gpud_logfwd_feed(&f, "no newline at the end", 21, 0);
    gpud_logfwd_flush(&f, 0);
    assert(nlines == 3 && !strcmp(lines[2], "no newline at the end"));
    reset();

    /* 6. the real fd 2 capture: stdio and raw writes, from two threads, through the pipe; the original
     * stderr (a file here) still receives the text; fd 2 is restored on stop */
    char path[] = "/tmp/gpud-logfwd-XXXXXX";
    int orig = mkstemp(path);
    assert(orig >= 0);
    int keep = dup(2);
    assert(dup2(orig, 2) >= 0);
    static struct gpud_logfwd_pipe p;
    assert(gpud_logfwd_start(&p, collect, NULL) == 0);
    assert(gpud_logfwd_start(&p, collect, NULL) == -EALREADY);
    fprintf(stderr, "mesa: warning: first via stdio\n");
    const char raw[] = "radv: raw write(2) line\n";
    assert(write(2, raw, sizeof(raw) - 1) == (ssize_t)sizeof(raw) - 1);
    for (unsigned i = 0; i < 10; i++) fprintf(stderr, "zink: distinct %u\n", i);
    for (unsigned i = 0; i < 300; i++) fprintf(stderr, "ZINK: same compile failure\n");
    fflush(stderr);
    gpud_logfwd_stop(&p);
    assert(gpud_logfwd_active == NULL);
    fprintf(stderr, "after stop\n"); /* back on the original descriptor, not the pipe */
    fflush(stderr);
    assert(count_containing("first via stdio") == 1 && count_containing("raw write(2) line") == 1);
    assert(count_containing("zink: distinct") == 10);
    assert(count_containing("ZINK: same compile failure") >= 1 && count_containing("repeated") >= 1);
    assert(count_containing("after stop") == 0);
    char content[16384] = {0};
    assert(lseek(orig, 0, SEEK_SET) == 0);
    ssize_t got = read(orig, content, sizeof(content) - 1);
    assert(got > 0 && strstr(content, "first via stdio") && strstr(content, "raw write(2) line") && strstr(content, "after stop"));
    dup2(keep, 2);
    close(keep);
    close(orig);
    unlink(path);
    reset();
    printf("GPUD_LOGFWD PASS\n");
    return 0;
}
