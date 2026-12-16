/* Rate-limited, de-duplicated forwarding of the guest's console text (the core's kernel-log ring and the journal/Xorg followers)
 * to the compositor log.  R20 pushed 1436 identical rsyslog 'No space left' lines through the 9530 stream in 32 s before the console
 * died, and every guest line also arrived twice (kernel ring + journal follower).  Per source: the gpud forwarder's engine
 * (gpu-server/vtest/gpud_logfwd.h: lines, 40/s burst 80, back-to-back repeats collapsed, drops counted and reported);
 * across sources: a line already forwarded by the other source in the last 5 s is an echo and is dropped (counted).
 * Header-only; host test compositor/tests/guest-log.c. */
#ifndef PS5WL_GUEST_LOG_H
#define PS5WL_GUEST_LOG_H
#include "../../gpu-server/vtest/gpud_logfwd.h"
#include <pthread.h>

#define GUEST_LOG_SOURCES 2
#define GUEST_LOG_ECHO_RING 256u
#define GUEST_LOG_ECHO_MS 5000u

typedef void (*guest_log_sink_fn)(const char *source, const char *text);

struct guest_log {
    guest_log_sink_fn sink;
    pthread_mutex_t mu;
    struct gpud_logfwd src[GUEST_LOG_SOURCES];
    const char *name[GUEST_LOG_SOURCES];
    uint64_t echo_hash[GUEST_LOG_ECHO_RING], echo_ms[GUEST_LOG_ECHO_RING];
    uint8_t echo_src[GUEST_LOG_ECHO_RING];
    unsigned echo_next;
    uint64_t echoes;
    unsigned current;            /* the source whose line is being emitted (under mu) */
    uint64_t now_ms;             /* the clock of the call in progress */
};

/* A line's identity across sources: its text after the host name ("ps5-lkl ") when present (journal and kernel-ring lines
 * differ only in their timestamp prefix), else after a leading "[ seconds.micro] ". */
static inline uint64_t guest_log_key(const char *line)
{
    const char *p = strstr(line, "ps5-lkl ");
    if (p) p += 8;
    else {
        p = line;
        if (*p == '[') { const char *q = strchr(p, ']'); if (q) p = q + 1; }
        while (*p == ' ') p++;
    }
    uint64_t h = 1469598103934665603ull;
    for (; *p; p++) { h ^= (unsigned char)*p; h *= 1099511628211ull; }
    return h | 1u;
}

/* The core's own diagnostics ("ps5: prof w=", "ps5: pri ", "ps5: lease: ", "ps5: bind who", ...: about 120 lines per 15 s window) are what a
 * run exists to capture: they draw on the engine's priority bucket, so a guest storm cannot drop them. */
static inline bool guest_log_is_core_line(const char *line)
{
    if (line[0] == '[') { const char *q = strchr(line, ']'); if (q) line = q + 1; }
    while (*line == ' ') line++;
    return !strncmp(line, "ps5: ", 5);
}

/* The periodic block timings and scanout refusal must never disappear behind
 * the core priority bucket (or its identical-line collapse). */
static inline bool guest_log_capture_line(const char *line)
{
    if (line[0] == '[') { const char *q = strchr(line, ']'); if (q) line = q + 1; }
    while (*line == ' ') line++;
    return !strncmp(line, "ps5: blkdiag ", 13) ||
        !strncmp(line, "ps5: deep ", 10) ||   /* stage G of the deep snapshot: every line is unique (it carries its own tid or key) and none may collapse */
        !strncmp(line, "ps5: ft blk.", 12) ||
        !strncmp(line, "ps5: gpu SET_SCANOUT rejected", 29) ||
        !strncmp(line, "ps5: gpu ctx create ", sizeof("ps5: gpu ctx create ") - 1) ||
        !strncmp(line, "ps5: lease: ", 12) ||
        !strncmp(line, "ps5: gpu fault ", 15) ||
        strstr(line, "SIGBUS") != NULL;
}

static inline void guest_log_emit(void *ctx, const char *text)
{
    struct guest_log *g = ctx;
    if (!strncmp(text, "[", 1) && strstr(text, "lines dropped")) {   /* the engine's own notes pass straight through */
        g->sink(g->name[g->current], text);
        return;
    }
    uint64_t key = guest_log_key(text);
    for (unsigned i = 0; i < GUEST_LOG_ECHO_RING; i++)
        if (g->echo_hash[i] == key && g->echo_src[i] != g->current && g->now_ms - g->echo_ms[i] <= GUEST_LOG_ECHO_MS) {
            g->echoes++;
            return;
        }
    g->echo_hash[g->echo_next] = key;
    g->echo_ms[g->echo_next] = g->now_ms;
    g->echo_src[g->echo_next] = (uint8_t)g->current;
    g->echo_next = (g->echo_next + 1) % GUEST_LOG_ECHO_RING;
    g->sink(g->name[g->current], text);
}

static inline void guest_log_init(struct guest_log *g, guest_log_sink_fn sink, const char *name0, const char *name1, uint64_t now_ms)
{
    memset(g, 0, sizeof(*g));
    g->sink = sink;
    g->name[0] = name0; g->name[1] = name1;
    pthread_mutex_init(&g->mu, NULL);
    for (unsigned i = 0; i < GUEST_LOG_SOURCES; i++) {
        gpud_logfwd_init(&g->src[i], guest_log_emit, g, now_ms);
        g->src[i].priority = guest_log_is_core_line;
        g->src[i].exempt = guest_log_capture_line;
    }
}

/* Bytes read from one source (partial lines carry over to the next call). */
static inline void guest_log_feed(struct guest_log *g, unsigned source, const char *data, size_t n, uint64_t now_ms)
{
    pthread_mutex_lock(&g->mu);
    g->current = source; g->now_ms = now_ms;
    gpud_logfwd_feed(&g->src[source], data, n, now_ms);
    pthread_mutex_unlock(&g->mu);
}

/* A quiet moment: report pending repeats and drops of every source. */
static inline void guest_log_idle(struct guest_log *g, uint64_t now_ms)
{
    pthread_mutex_lock(&g->mu);
    g->now_ms = now_ms;
    for (unsigned i = 0; i < GUEST_LOG_SOURCES; i++) {
        g->current = i;
        gpud_logfwd_refill(&g->src[i], now_ms);    /* a quiet period earns the tokens that pay for the drop note */
        gpud_logfwd_settle(&g->src[i], now_ms, false);
    }
    pthread_mutex_unlock(&g->mu);
}
#endif
