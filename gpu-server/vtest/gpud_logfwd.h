/* Default-off forwarding of the process's stderr (Mesa/Zink/RADV and anything else that logs there)
 * to the console collector (compile with PS5WL_GPUD_LOG_FWD=1).
 *
 * Mesa's logger writes to stderr and nothing reads it on the console; vrend/virgl messages already
 * reach ps5log through the Venus debug logger.  Enabled, fd 2 is replaced by a pipe; a reader thread
 * splits it into lines and hands them to an emit callback (ps5log on the console) through a rate
 * limiter, so a shader-compile storm cannot flood the collector:
 *   - at most GPUD_LOGFWD_RATE lines/s sustained, GPUD_LOGFWD_BURST in a burst;
 *   - an identical line repeated back to back costs nothing and is reported once as "repeated N times";
 *   - lines over GPUD_LOGFWD_LINE bytes are cut and marked "...";
 *   - dropped lines are counted and reported as "[N lines dropped]" when the stream calms down.
 * Mesa messages stay on the original stderr as well (written only when the descriptor would not block).
 *
 * The line engine is pure (tests/gpud-logfwd.c); the pipe and thread are plain POSIX. */
#ifndef PS5WL_GPUD_LOGFWD_H
#define PS5WL_GPUD_LOGFWD_H

#include <errno.h>
#include <poll.h>
#include <pthread.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#define GPUD_LOGFWD_LINE 480u
#define GPUD_LOGFWD_RATE 40u
#define GPUD_LOGFWD_BURST 80u
/* Lines the owner marks as priority (the guest core's own "ps5: " diagnostics on the console) draw on a separate bucket: a storm of
 * ordinary lines cannot starve them, and they cannot starve the ordinary ones. */
#define GPUD_LOGFWD_PRIO_RATE 200u
#define GPUD_LOGFWD_PRIO_BURST 400u

typedef void (*gpud_logfwd_emit_fn)(void *ctx, const char *text);

struct gpud_logfwd {
    gpud_logfwd_emit_fn emit;
    bool (*priority)(const char *line);   /* NULL: every line is ordinary */
    bool (*exempt)(const char *line);     /* NULL: all lines use the token buckets */
    void *ctx;
    char line[GPUD_LOGFWD_LINE + 4];
    size_t len;
    bool truncated;
    char last[GPUD_LOGFWD_LINE + 4];
    unsigned repeats;      /* back-to-back copies of last not yet reported */
    uint64_t dropped;      /* lines refused by the limiter, not yet reported */
    uint64_t tokens_milli; /* token bucket, 1000 = one line */
    uint64_t prio_tokens_milli;
    uint64_t refill_ms;
    uint64_t note_ms;      /* last drop report */
    uint64_t emitted, total_dropped;
};

static inline void gpud_logfwd_init(struct gpud_logfwd *f, gpud_logfwd_emit_fn emit, void *ctx, uint64_t now_ms)
{
    memset(f, 0, sizeof(*f));
    f->emit = emit;
    f->ctx = ctx;
    f->tokens_milli = (uint64_t)GPUD_LOGFWD_BURST * 1000u;
    f->prio_tokens_milli = (uint64_t)GPUD_LOGFWD_PRIO_BURST * 1000u;
    f->refill_ms = now_ms;
    f->note_ms = now_ms;
}

static inline void gpud_logfwd_refill(struct gpud_logfwd *f, uint64_t now_ms)
{
    if (now_ms > f->refill_ms) {
        f->tokens_milli += (now_ms - f->refill_ms) * GPUD_LOGFWD_RATE;
        if (f->tokens_milli > (uint64_t)GPUD_LOGFWD_BURST * 1000u) f->tokens_milli = (uint64_t)GPUD_LOGFWD_BURST * 1000u;
        f->prio_tokens_milli += (now_ms - f->refill_ms) * GPUD_LOGFWD_PRIO_RATE;
        if (f->prio_tokens_milli > (uint64_t)GPUD_LOGFWD_PRIO_BURST * 1000u)
            f->prio_tokens_milli = (uint64_t)GPUD_LOGFWD_PRIO_BURST * 1000u;
    }
    f->refill_ms = now_ms;
}

static inline void gpud_logfwd_note(struct gpud_logfwd *f, const char *what, uint64_t n)
{
    char buf[96];
    snprintf(buf, sizeof(buf), "[%llu %s]", (unsigned long long)n, what);
    f->emit(f->ctx, buf);
}

/* Report what the limiter swallowed: repeats before the next different line; drops at most every 5 s while
 * the storm lasts (a note per line would eat half the budget), or at once when the stream goes idle (force). */
static inline void gpud_logfwd_settle(struct gpud_logfwd *f, uint64_t now_ms, bool force)
{
    if (f->repeats) {
        char buf[GPUD_LOGFWD_LINE + 64];
        snprintf(buf, sizeof(buf), "%s [repeated %u more times]", f->last, f->repeats);
        f->repeats = 0;
        f->emit(f->ctx, buf);
        f->emitted++;
    }
    if (f->dropped && (force || now_ms - f->note_ms >= 5000u) && f->tokens_milli >= 1000u) {
        f->tokens_milli -= 1000u;
        gpud_logfwd_note(f, "log lines dropped by the rate limit", f->dropped);
        f->total_dropped += f->dropped;
        f->dropped = 0;
        f->note_ms = now_ms;
    }
}

/* ps5log() also writes "[<ms> ms] <app>: text" to fd 2.  Those lines already reached the console log directly; forwarding
 * them again re-emits them as "gpud stderr: [<ms> ms] ..." and the stream feeds itself, so they are dropped here. */
static inline bool gpud_logfwd_is_ps5log(const char *line)
{
    if (line[0] != '[') return false;
    size_t i = 1;
    while (line[i] >= '0' && line[i] <= '9') i++;
    return i > 1 && !strncmp(line + i, " ms] ", 5);
}

static inline void gpud_logfwd_line(struct gpud_logfwd *f, uint64_t now_ms)
{
    f->line[f->len] = '\0';
    if (gpud_logfwd_is_ps5log(f->line)) {
        f->len = 0;
        f->truncated = false;
        return;
    }
    if (f->truncated) memcpy(f->line + GPUD_LOGFWD_LINE - 3, "...", 4);
    gpud_logfwd_refill(f, now_ms);
    bool exempt = f->exempt && f->exempt(f->line);
    if (!exempt && f->emitted && !strcmp(f->line, f->last) && !f->truncated) {
        f->repeats++;
    } else {
        gpud_logfwd_settle(f, now_ms, false);
        uint64_t *bucket = f->priority && f->priority(f->line) ? &f->prio_tokens_milli : &f->tokens_milli;
        if (exempt || *bucket >= 1000u) {
            if (!exempt) *bucket -= 1000u;
            f->emit(f->ctx, f->line);
            f->emitted++;
            memcpy(f->last, f->line, sizeof(f->last));
        } else {
            f->dropped++;
        }
    }
    f->len = 0;
    f->truncated = false;
}

/* Feed bytes read from the pipe. Empty lines are skipped. */
static inline void gpud_logfwd_feed(struct gpud_logfwd *f, const char *data, size_t n, uint64_t now_ms)
{
    for (size_t i = 0; i < n; i++) {
        char ch = data[i];
        if (ch == '\n' || ch == '\r') {
            if (f->len) gpud_logfwd_line(f, now_ms);
            continue;
        }
        if (f->len < GPUD_LOGFWD_LINE) f->line[f->len++] = (ch >= 32 && ch < 127) || ch == '\t' ? ch : '?';
        else f->truncated = true;
    }
}

/* Idle tick / shutdown: a partial line, pending repeats and drops are reported. */
static inline void gpud_logfwd_flush(struct gpud_logfwd *f, uint64_t now_ms)
{
    if (f->len) gpud_logfwd_line(f, now_ms);
    gpud_logfwd_refill(f, now_ms);
    gpud_logfwd_settle(f, now_ms, true);
}

static inline uint64_t gpud_logfwd_now_ms(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (uint64_t)t.tv_sec * 1000u + (uint64_t)t.tv_nsec / 1000000u;
}

/* ---- fd 2 capture ---- */
struct gpud_logfwd_pipe {
    struct gpud_logfwd engine;
    int rd, wr, saved_stderr;
    pthread_t thread;
    bool started;
};

static struct gpud_logfwd_pipe *gpud_logfwd_active;

static inline void *gpud_logfwd_main(void *arg)
{
    struct gpud_logfwd_pipe *p = arg;
    char buf[1024];
    for (;;) {
        struct pollfd pfd = {.fd = p->rd, .events = POLLIN};
        int pr = poll(&pfd, 1, 1000);
        if (pr < 0 && errno == EINTR) continue;
        if (pr == 0) {
            gpud_logfwd_flush(&p->engine, gpud_logfwd_now_ms());
            continue;
        }
        if (pr < 0) break;
        ssize_t n = read(p->rd, buf, sizeof(buf));
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) break; /* every writer closed: shutdown */
        if (p->saved_stderr >= 0) {
            struct pollfd out = {.fd = p->saved_stderr, .events = POLLOUT};
            if (poll(&out, 1, 0) == 1 && (out.revents & POLLOUT)) {
                ssize_t w = write(p->saved_stderr, buf, (size_t)n);
                (void)w; /* best effort, never block the producer */
            }
        }
        gpud_logfwd_feed(&p->engine, buf, (size_t)n, gpud_logfwd_now_ms());
    }
    gpud_logfwd_flush(&p->engine, gpud_logfwd_now_ms());
    return NULL;
}

/* Replace fd 2 by a pipe whose lines go to emit(). 0 or -errno. */
static inline int gpud_logfwd_start(struct gpud_logfwd_pipe *p, gpud_logfwd_emit_fn emit, void *ctx)
{
    int fds[2];
    if (gpud_logfwd_active) return -EALREADY;
    memset(p, 0, sizeof(*p));
    if (pipe(fds)) return -errno;
    p->rd = fds[0];
    p->wr = fds[1];
    p->saved_stderr = dup(2);
    gpud_logfwd_init(&p->engine, emit, ctx, gpud_logfwd_now_ms());
    if (dup2(p->wr, 2) < 0) {
        int err = errno;
        close(p->rd);
        close(p->wr);
        if (p->saved_stderr >= 0) close(p->saved_stderr);
        return -err;
    }
    int err = pthread_create(&p->thread, NULL, gpud_logfwd_main, p);
    if (err) {
        if (p->saved_stderr >= 0) dup2(p->saved_stderr, 2);
        close(p->rd);
        close(p->wr);
        if (p->saved_stderr >= 0) close(p->saved_stderr);
        return -err;
    }
    p->started = true;
    gpud_logfwd_active = p;
    return 0;
}

/* Restore fd 2, drain, stop the reader. */
static inline void gpud_logfwd_stop(struct gpud_logfwd_pipe *p)
{
    if (!p->started) return;
    if (p->saved_stderr >= 0) dup2(p->saved_stderr, 2);
    close(p->wr); /* the reader sees EOF once the last copy of the write end is gone */
    pthread_join(p->thread, NULL);
    close(p->rd);
    if (p->saved_stderr >= 0) close(p->saved_stderr);
    p->started = false;
    gpud_logfwd_active = NULL;
}

#endif
