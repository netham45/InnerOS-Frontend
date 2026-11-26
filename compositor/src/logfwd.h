/* Rate-limited line forwarding for the guest text the session relays to the console log (guest_log.h): lines are cut at
 * LOGFWD_LINE bytes, an identical line repeated back to back is reported once as "repeated N more times", sustained and burst
 * rates are bounded, and dropped lines are counted and reported when the stream calms down.
 * The line engine is pure (tests/guest-log.c). */
#ifndef PS5WL_LOGFWD_H
#define PS5WL_LOGFWD_H

#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#define LOGFWD_LINE 480u
#define LOGFWD_RATE 40u
#define LOGFWD_BURST 80u
/* Lines the owner marks as priority (the guest core's own "ps5: " diagnostics on the console) draw on a separate bucket: a storm of
 * ordinary lines cannot starve them, and they cannot starve the ordinary ones. */
#define LOGFWD_PRIO_RATE 200u
#define LOGFWD_PRIO_BURST 400u

typedef void (*ps5_logfwd_emit_fn)(void *ctx, const char *text);

struct ps5_logfwd {
    ps5_logfwd_emit_fn emit;
    bool (*priority)(const char *line);   /* NULL: every line is ordinary */
    void *ctx;
    char line[LOGFWD_LINE + 4];
    size_t len;
    bool truncated;
    char last[LOGFWD_LINE + 4];
    unsigned repeats;      /* back-to-back copies of last not yet reported */
    uint64_t dropped;      /* lines refused by the limiter, not yet reported */
    uint64_t tokens_milli; /* token bucket, 1000 = one line */
    uint64_t prio_tokens_milli;
    uint64_t refill_ms;
    uint64_t note_ms;      /* last drop report */
    uint64_t emitted, total_dropped;
};

static inline void ps5_logfwd_init(struct ps5_logfwd *f, ps5_logfwd_emit_fn emit, void *ctx, uint64_t now_ms)
{
    memset(f, 0, sizeof(*f));
    f->emit = emit;
    f->ctx = ctx;
    f->tokens_milli = (uint64_t)LOGFWD_BURST * 1000u;
    f->prio_tokens_milli = (uint64_t)LOGFWD_PRIO_BURST * 1000u;
    f->refill_ms = now_ms;
    f->note_ms = now_ms;
}

static inline void ps5_logfwd_refill(struct ps5_logfwd *f, uint64_t now_ms)
{
    if (now_ms > f->refill_ms) {
        f->tokens_milli += (now_ms - f->refill_ms) * LOGFWD_RATE;
        if (f->tokens_milli > (uint64_t)LOGFWD_BURST * 1000u) f->tokens_milli = (uint64_t)LOGFWD_BURST * 1000u;
        f->prio_tokens_milli += (now_ms - f->refill_ms) * LOGFWD_PRIO_RATE;
        if (f->prio_tokens_milli > (uint64_t)LOGFWD_PRIO_BURST * 1000u)
            f->prio_tokens_milli = (uint64_t)LOGFWD_PRIO_BURST * 1000u;
    }
    f->refill_ms = now_ms;
}

static inline void ps5_logfwd_note(struct ps5_logfwd *f, const char *what, uint64_t n)
{
    char buf[96];
    snprintf(buf, sizeof(buf), "[%llu %s]", (unsigned long long)n, what);
    f->emit(f->ctx, buf);
}

/* Report what the limiter swallowed: repeats before the next different line; drops at most every 5 s while
 * the storm lasts (a note per line would eat half the budget), or at once when the stream goes idle (force). */
static inline void ps5_logfwd_settle(struct ps5_logfwd *f, uint64_t now_ms, bool force)
{
    if (f->repeats) {
        char buf[LOGFWD_LINE + 64];
        snprintf(buf, sizeof(buf), "%s [repeated %u more times]", f->last, f->repeats);
        f->repeats = 0;
        f->emit(f->ctx, buf);
        f->emitted++;
    }
    if (f->dropped && (force || now_ms - f->note_ms >= 5000u) && f->tokens_milli >= 1000u) {
        f->tokens_milli -= 1000u;
        ps5_logfwd_note(f, "log lines dropped by the rate limit", f->dropped);
        f->total_dropped += f->dropped;
        f->dropped = 0;
        f->note_ms = now_ms;
    }
}

/* ps5log() also writes "[<ms> ms] <app>: text" to fd 2.  Those lines already reached the console log directly; forwarding
 * them again re-emits them as "stderr: [<ms> ms] ..." and the stream feeds itself, so they are dropped here. */
static inline bool ps5_logfwd_is_ps5log(const char *line)
{
    if (line[0] != '[') return false;
    size_t i = 1;
    while (line[i] >= '0' && line[i] <= '9') i++;
    return i > 1 && !strncmp(line + i, " ms] ", 5);
}

static inline void ps5_logfwd_line(struct ps5_logfwd *f, uint64_t now_ms)
{
    f->line[f->len] = '\0';
    if (ps5_logfwd_is_ps5log(f->line)) {
        f->len = 0;
        f->truncated = false;
        return;
    }
    if (f->truncated) memcpy(f->line + LOGFWD_LINE - 3, "...", 4);
    ps5_logfwd_refill(f, now_ms);
    if (f->emitted && !strcmp(f->line, f->last) && !f->truncated) {
        f->repeats++;
    } else {
        ps5_logfwd_settle(f, now_ms, false);
        uint64_t *bucket = f->priority && f->priority(f->line) ? &f->prio_tokens_milli : &f->tokens_milli;
        if (*bucket >= 1000u) {
            *bucket -= 1000u;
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
static inline void ps5_logfwd_feed(struct ps5_logfwd *f, const char *data, size_t n, uint64_t now_ms)
{
    for (size_t i = 0; i < n; i++) {
        char ch = data[i];
        if (ch == '\n' || ch == '\r') {
            if (f->len) ps5_logfwd_line(f, now_ms);
            continue;
        }
        if (f->len < LOGFWD_LINE) f->line[f->len++] = (ch >= 32 && ch < 127) || ch == '\t' ? ch : '?';
        else f->truncated = true;
    }
}

/* Idle tick / shutdown: a partial line, pending repeats and drops are reported. */
static inline void ps5_logfwd_flush(struct ps5_logfwd *f, uint64_t now_ms)
{
    if (f->len) ps5_logfwd_line(f, now_ms);
    ps5_logfwd_refill(f, now_ms);
    ps5_logfwd_settle(f, now_ms, true);
}

static inline uint64_t ps5_logfwd_now_ms(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (uint64_t)t.tv_sec * 1000u + (uint64_t)t.tv_nsec / 1000000u;
}

#endif
