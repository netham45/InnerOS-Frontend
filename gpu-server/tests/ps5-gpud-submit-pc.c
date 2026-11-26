/* Host-native test of vtest.c's real signal lifecycle and histogram logic.
 * Parent verification (no PS5 execution):
 * cc -std=gnu11 -O2 -Wall -Wextra -Werror -pthread
 *    gpu-server/tests/ps5-gpud-submit-pc.c -o build/ps5-gpud-submit-pc
 * build/ps5-gpud-submit-pc
 * Uses Linux's REG_RIP only for host delivery; the PS5 mc_len/offset is the
 * independently measured layout in compositor/src/backend/ps5/safety.c.
 */
#define PS5WL_GPUD_SUBMIT_PC_PROFILE_TEST 1
#include "../vtest/vtest.c"
#include <assert.h>
#include <stdlib.h>

static char logs[8][1536];
static unsigned log_count;
void gpud_submit_pc_test_log(const char *line)
{
    assert(log_count < sizeof(logs) / sizeof(logs[0]));
    snprintf(logs[log_count++], sizeof(logs[0]), "%s", line);
}

static atomic_bool busy, finished;
static struct gpud_submit_pc_slot slot;
static unsigned last_attempts, last_valid, last_invalid, last_failed;
static volatile unsigned long cpu_sink;
static void *work(void *arg)
{
    bool mask_worker = arg != NULL;
    sigset_t block, previous;
    sigemptyset(&block);
    sigaddset(&block, SIGUSR1);
    if (mask_worker) assert(!pthread_sigmask(SIG_BLOCK, &block, &previous));
    struct gpud_submit_pc_request r;
    bool enabled = gpud_submit_pc_begin(&slot, &r);
    assert(enabled == !mask_worker);
    atomic_store(&busy, true);
    uint64_t start = gpud_submit_pc_now();
    while (gpud_submit_pc_now() - start <= 1100 || !atomic_load(&finished))
        cpu_sink = cpu_sink * 1664525ul + 1013904223ul;
    if (enabled) {
        gpud_submit_pc_end(&slot, &r, 7, 0x1234);
        last_attempts = r.attempts;
        last_valid = (unsigned)r.valid;
        last_invalid = (unsigned)r.invalid;
        last_failed = r.send_failed;
        sigset_t pending;
        assert(!sigpending(&pending));
        assert(sigismember(&pending, SIGUSR1) == 0);
    }
    if (mask_worker) assert(!pthread_sigmask(SIG_SETMASK, &previous, NULL));
    return NULL;
}

static void round_trip(bool mask_worker, bool cap)
{
    atomic_store(&busy, false);
    atomic_store(&finished, false);
    pthread_t thread;
    assert(!pthread_create(&thread, NULL, work, mask_worker ? &thread : NULL));
    while (!atomic_load(&busy)) {
        struct timespec pause = {0, 1000000};
        nanosleep(&pause, NULL);
    }
    /* Forced virtual tick timestamps exercise the cap without 32 seconds of
     * wall time, while the signal recipient does real >1s CPU work. */
    for (unsigned i = 0; i < (cap ? 40u : 2u); i++) {
        gpud_submit_pc_tick(&slot, gpud_submit_pc_now() + 1000 + i * 1000ull);
        struct timespec pause = {0, 1000000};
        nanosleep(&pause, NULL);
    }
    atomic_store(&finished, true);
    assert(!pthread_join(thread, NULL));
    assert(slot.request == NULL);
    unsigned before = log_count;
    gpud_submit_pc_tick(&slot, UINT64_MAX); /* Idle/reused slot: no send. */
    assert(before == log_count && slot.request == NULL);
    if (mask_worker) assert(before == 0);
    else {
        assert(before > 0);
        assert(last_attempts == (cap ? GPUD_SUBMIT_PC_CAP : 2u));
        assert(last_valid > 0 && last_valid <= GPUD_SUBMIT_PC_CAP);
        assert(last_invalid == 0); /* Native host ucontext remained valid. */
        assert(last_valid + last_invalid + last_failed <= last_attempts);
        assert(strstr(logs[before - 1], "ctx=7 cmd=4660") != NULL);
        assert(strstr(logs[before - 1], "histogram= 0x") != NULL);
    }
}
static void conflict_handler(int sig) { (void)sig; }
int main(void)
{
    struct sigaction conflicting = {.sa_handler = conflict_handler}, previous;
    sigemptyset(&conflicting.sa_mask);
    assert(!sigaction(SIGUSR1, &conflicting, &previous));
    assert(!gpud_submit_pc_install());
    assert(!gpud_submit_pc_enabled);
    assert(!sigaction(SIGUSR1, &previous, NULL));
    sigset_t block, original;
    sigemptyset(&block);
    sigaddset(&block, SIGUSR1);
    assert(!pthread_sigmask(SIG_BLOCK, &block, &original));
    assert(!gpud_submit_pc_install());
    assert(!gpud_submit_pc_enabled);
    assert(!pthread_sigmask(SIG_SETMASK, &original, NULL));
    assert(gpud_submit_pc_install());
    round_trip(true, false); /* worker mask must not publish a request */
    round_trip(false, true); /* cap, actual samples, one bounded histogram */
    assert(log_count == 1);
    round_trip(false, false); /* same slot, different pthread and request */
    assert(log_count == 2 && last_attempts == 2);
    gpud_submit_pc_uninstall();
    struct sigaction restored;
    assert(!sigaction(SIGUSR1, NULL, &restored));
    assert(restored.sa_handler == SIG_DFL);
    puts("gpud submit-PC native lifecycle/cap fixture passed");
    return 0;
}
