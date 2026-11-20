/* Replay the decisive lines of three real g17 console logs, then check that
 * the guest starter always reaches attach independently of PulseAudio's log
 * sequence, while the Wayland event loop continues to heartbeat. These
 * fixtures are observations, not a substitute for the live audio worker. */
#include "../src/session.h"
#include "../src/session_start_async.h"

#include <assert.h>
#include <errno.h>
#include <stdbool.h>
#include <stdio.h>
#include <string.h>
#include <time.h>
#include <wayland-server-core.h>

struct replay {
    struct wl_event_loop *loop;
    struct wl_event_source *tick;
    bool finished;
    int result, ticks, attaches, boots;
};

static int attach(void *ctx) {
    struct replay *r = ctx;
    r->attaches++;
    /* Longer than the real PS5 heartbeat watchdog's three-second threshold. */
    struct timespec pause = { .tv_sec = 3, .tv_nsec = 200000000L };
    nanosleep(&pause, NULL);
    return 0;
}
static int boot(void *ctx) { ((struct replay *)ctx)->boots++; return 0; }
static int guest_state(void *ctx) { (void)ctx; return PS5WL_GUEST_STOPPED; }
static int halt(void *ctx, unsigned timeout_ms) { (void)ctx; (void)timeout_ms; return 0; }
static int detach(void *ctx) { (void)ctx; return 0; }
static int heartbeat(void *ctx) {
    struct replay *r = ctx;
    r->ticks++;
    wl_event_source_timer_update(r->tick, 100);
    return 0;
}
static void started(void *ctx, int result) {
    struct replay *r = ctx;
    r->result = result;
    r->finished = true;
}

/* Real console observations identify the three formerly distinct failures.
 * None controls guest startup: slot 362 is kqueue, not an audio-module slot. */
static bool replay_log(const char *path, const char *kind) {
    FILE *file = fopen(path, "r");
    if (!file) fprintf(stderr, "cannot open g17 replay %s: errno=%d (%s)\n",
                       path, errno, strerror(errno));
    assert(file);
    unsigned loaded = 0;
    bool reported_ready = false, saw_terminal = false;
    char line[2048];
    const char *names[] = {"module-ps5-sink", "module-native-protocol-unix",
                           "module-native-protocol-tcp", "module-suspend-on-idle"};
    while (fgets(line, sizeof(line), file)) {
        if (strstr(line, "Loaded \"module-")) {
            for (unsigned i = 0; i < 4; i++)
                if (strstr(line, names[i])) loaded |= 1u << i;
        }
        if (strstr(line, "embedded PulseAudio 17.0 ready")) {
            assert(loaded == 15);
            reported_ready = true;
        }
        if (strstr(line, "ml_attach clone sysent slot=362") ||
            strstr(line, "WATCHDOG main-loop heartbeat stalled") ||
            strstr(line, "audio modules did not become ready")) {
            saw_terminal = true;
            if (strcmp(kind, "diag") == 0)
                assert(strstr(line, "slot=362") && !reported_ready);
            if (strcmp(kind, "audio") == 0)
                assert(strstr(line, "WATCHDOG") && reported_ready);
            if (strcmp(kind, "safe") == 0)
                assert(strstr(line, "audio modules did not become ready") && reported_ready);
            break;
        }
    }
    fclose(file);
    assert(saw_terminal);
    return reported_ready;
}

int main(int argc, char **argv) {
    assert(argc == 3);
    bool logged_ready = replay_log(argv[1], argv[2]);
    struct replay r = {0};
    r.loop = wl_event_loop_create();
    assert(r.loop);
    r.tick = wl_event_loop_add_timer(r.loop, heartbeat, &r);
    assert(r.tick && wl_event_source_timer_update(r.tick, 100) == 0);
    const struct ps5wl_session_ops ops = {
        .ctx = &r, .name = "g17-log-replay", .attach = attach, .boot = boot,
        .guest_state = guest_state, .halt = halt, .detach = detach,
    };
    struct ps5wl_session *session = ps5wl_session_create(r.loop, &ops, NULL, NULL, NULL);
    assert(session);
    struct ps5wl_session_start_job *job = ps5wl_session_start_async(r.loop, session,
        started, &r);
    assert(job);
    for (unsigned i = 0; i < 650 && !r.finished; i++) {
        assert(wl_event_loop_dispatch(r.loop, 100) == 0);
    }
    assert(r.finished);
    assert(r.result == 0 && r.attaches == 1 && r.boots == 1);
    assert(r.ticks >= 25); /* heartbeat survived a 3.2-second attach */
    ps5wl_session_start_job_destroy(job);
    ps5wl_session_destroy(session);
    wl_event_source_remove(r.tick);
    wl_event_loop_destroy(r.loop);
    printf("PASS replay %s: observed_ready=%d attach=%d boot=%d heartbeat_ticks=%d\n",
           argv[2], logged_ready, r.attaches, r.boots, r.ticks);
    return 0;
}
