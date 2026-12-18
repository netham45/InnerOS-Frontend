/* PF host CPU sampler: one bounded sample set per second. See hcpu.h. */
#include "hcpu.h"

#if defined(PS5WL_PF) && PS5WL_PF
#include <errno.h>
#include <pthread.h>
#include <stdatomic.h>
#include <string.h>
#include <time.h>
#ifdef __FreeBSD__
#include <pthread_np.h>
#include <sys/rtprio.h>
#endif

#include "pf.h"
#include "ps5log.h"

/* Heap accounting (common/census/ps5wl_heap_account.c): its pf HEAP_* record set is taken on this non-realtime sampler thread, every 2 s.  Weak: absent in a
 * build without the allocation census. */
extern void ps5wl_heap_account_tick(uint64_t now_ns) __attribute__((weak));

enum {
#define PF_KIND(name, value, fields) name = value,
#include "pf_kinds_hcpu.h"
#undef PF_KIND
};

#define THREAD_SLOTS (2u * HCPU_MAX_THREADS)
#define UNKNOWN_DELTA 2047u
#define SET_PERIOD_NS UINT64_C(1000000000)
/* The PF ring holds 256 records and the printer drains it every
 * HCPU_DRAIN_NS between windows, so emit in bursts well under that. */
#define BURST 128u
#define BURST_PAUSE_NS UINT64_C(25000000)

struct observed_thread {
    struct hcpu_thread t;
    uint64_t delta_us; /* UINT64_MAX: no baseline in the previous set */
};

struct hcpu_set {
    uint64_t t, hw_t, core_mhz[2], gfx_mhz, cpu_temp, soc_temp, thermal_rc;
    unsigned threads, processes;
    uint32_t core_pid, error, dropped, source, accepted;
    uint16_t slots[THREAD_SLOTS]; /* 1-based indexes, zero means empty */
    struct hcpu_process process[HCPU_MAX_THREADS];
    struct observed_thread thread[HCPU_MAX_THREADS];
};

static struct hcpu_set sets[2];
static unsigned current;
static int have_previous;
static struct hcpu_source source;

static uint64_t words(uint32_t low, uint32_t high)
{
    return low | ((uint64_t)high << 32);
}

uint32_t hcpu_pack_info(unsigned state, int lastcpu, int oncpu, unsigned priority)
{
    const uint32_t last = lastcpu >= 0 && lastcpu < 31 ? (uint32_t)lastcpu : 31u;
    const uint32_t on = oncpu >= 0 && oncpu < 31 ? (uint32_t)oncpu : 31u;
    return (state & 7u) | (last << 3) | (on << 8) | ((priority & 255u) << 13);
}

static unsigned thread_slot(uint32_t tid)
{
    return ((tid ^ (tid >> 11)) * UINT32_C(2654435761)) >> 21;
}

static const struct observed_thread *find_thread(const struct hcpu_set *set,
        uint32_t pid, uint32_t tid, uintptr_t identity, int match_identity)
{
    for (unsigned slot = thread_slot(tid); set->slots[slot];
            slot = (slot + 1) & (THREAD_SLOTS - 1)) {
        const struct observed_thread *t = &set->thread[set->slots[slot] - 1];
        if (t->t.tid == tid && t->t.pid == pid &&
                (!match_identity || t->t.identity == identity))
            return t;
    }
    return NULL;
}

int hcpu_has_thread(const struct hcpu_set *set, uint32_t pid, uint32_t tid)
{
    return find_thread(set, pid, tid, 0, 0) != NULL;
}

void hcpu_add_thread(struct hcpu_set *set, const struct hcpu_thread *thread)
{
    if (find_thread(set, thread->pid, thread->tid, thread->identity, 1)) {
        ++set->dropped;
        return;
    }
    if (set->threads == HCPU_MAX_THREADS) {
        ++set->dropped;
        return;
    }
    unsigned slot = thread_slot(thread->tid);
    while (set->slots[slot])
        slot = (slot + 1) & (THREAD_SLOTS - 1);
    struct observed_thread *t = &set->thread[set->threads++];
    t->t = *thread;
    t->delta_us = UINT64_MAX;
    set->slots[slot] = (uint16_t)set->threads;
}

void hcpu_add_process(struct hcpu_set *set, const struct hcpu_process *process)
{
    for (unsigned i = 0; i < set->processes; ++i)
        if (set->process[i].pid == process->pid) {
            ++set->dropped;
            return;
        }
    if (set->processes == HCPU_MAX_THREADS) {
        ++set->dropped;
        return;
    }
    set->process[set->processes++] = *process;
}

void hcpu_note_dropped(struct hcpu_set *set, uint32_t count)
{
    set->dropped += count;
}

void hcpu_set_source(struct hcpu_set *set, uint32_t src, uint32_t core_pid)
{
    set->source = src;
    set->core_pid = core_pid;
}

void hcpu_set_hardware(struct hcpu_set *set, uint64_t core_mhz0, uint64_t core_mhz1,
                       uint64_t gfx_mhz, uint64_t cpu_temp, uint64_t soc_temp,
                       uint64_t thermal_rc)
{
    set->core_mhz[0] = core_mhz0;
    set->core_mhz[1] = core_mhz1;
    set->gfx_mhz = gfx_mhz;
    set->cpu_temp = cpu_temp;
    set->soc_temp = soc_temp;
    set->thermal_rc = thermal_rc;
    set->hw_t = ps5pf_now_ns();
}

static void sleep_ns(uint64_t ns)
{
    struct timespec delay = { (time_t)(ns / UINT64_C(1000000000)),
                              (long)(ns % UINT64_C(1000000000)) };
    while (nanosleep(&delay, &delay) != 0 && errno == EINTR)
        ;
}

struct emitter {
    uint64_t t;
    unsigned sent;
};

/* The set is complete or truncated; PF itself accounts ring overflow. */
static void emit(struct emitter *e, uint32_t kind, uint32_t tid, uint64_t t0,
                 uint64_t t1, uint64_t a, uint64_t b, uint64_t c)
{
    if (e->sent && e->sent % BURST == 0)
        sleep_ns(BURST_PAUSE_NS);
    ps5pf_rec_comp(kind, tid, t0, t1, a, b, c);
    ++e->sent;
}

static void emit_thread(struct emitter *e, const struct observed_thread *o)
{
    const struct hcpu_thread *t = &o->t;
    uint64_t name0, name1;
    uint32_t tail;
    memcpy(&name0, t->name, sizeof(name0));
    memcpy(&name1, t->name + 8, sizeof(name1));
    memcpy(&tail, t->name + 16, sizeof(tail));
    emit(e, HCPU_NAME, t->tid, e->t, e->t, t->pid, name0, name1);
    if (tail)
        emit(e, HCPU_NAME_TAIL, t->tid, e->t, e->t, t->pid, tail, 0);
    if (o->delta_us != UINT64_MAX && o->delta_us >= UNKNOWN_DELTA) {
        emit(e, HCPU_WIDE, t->tid, e->t, e->t, t->info, o->delta_us, 0);
        return;
    }
    const uint32_t runtime = o->delta_us == UINT64_MAX ? UNKNOWN_DELTA : (uint32_t)o->delta_us;
    emit(e, HCPU_PACK, t->tid, e->t, e->t, words(t->info | (runtime << 21), 0), 0, 0);
}

static unsigned emit_set(const struct hcpu_set *set)
{
    struct emitter e = { .t = set->t };
    emit(&e, HCPU_STATUS, set->source, e.t, e.t, 1, words(set->accepted, set->core_pid),
         words(set->error, set->dropped));
    if (set->hw_t) {
        emit(&e, HCPU_CLOCK, 0, set->hw_t, set->hw_t, set->core_mhz[0], set->core_mhz[1],
             set->gfx_mhz);
        emit(&e, HCPU_THERM, 0, set->hw_t, set->hw_t, set->cpu_temp, set->soc_temp,
             set->thermal_rc);
    }
    emit(&e, HCPU_TICKS, 0, e.t, e.t, 0, 0, 0);
    for (unsigned i = 0; i < set->processes; ++i) {
        const struct hcpu_process *p = &set->process[i];
        uint64_t name0, name1;
        memcpy(&name0, p->name, sizeof(name0));
        memcpy(&name1, p->name + 8, sizeof(name1));
        emit(&e, HCPU_PROCESS_NAME, p->pid, e.t, e.t, name0, name1, 0);
        emit(&e, HCPU_PROCESS, p->pid, e.t, e.t, p->runtime_us, p->threads, p->ppid);
    }
    for (unsigned i = 0; i < set->threads; ++i)
        emit_thread(&e, &set->thread[i]);
    return e.sent;
}

static void sample_set(void)
{
    struct hcpu_set *set = &sets[current];
    const struct hcpu_set *previous = &sets[current ^ 1];
    memset(set, 0, sizeof(*set));
    set->t = ps5pf_now_ns();
    if (!set->t)
        return;
    const int rc = source.snapshot(set);
    if (rc) {
        set->error = (uint32_t)rc;
        set->threads = set->processes = 0;
    } else {
        set->accepted = 1;
    }
    if (source.hardware)
        source.hardware(set);
    if (have_previous)
        for (unsigned i = 0; i < set->threads; ++i) {
            struct observed_thread *o = &set->thread[i];
            const struct observed_thread *before = find_thread(previous, o->t.pid,
                o->t.tid, o->t.identity, 1);
            if (before && o->t.runtime_us >= before->t.runtime_us)
                o->delta_us = o->t.runtime_us - before->t.runtime_us;
        }
    const unsigned sent = emit_set(set);
    static int first = 1;
    if (first) {
        first = 0;
        ps5log("pf hcpu first set rc=%d source=%u threads=%u processes=%u records=%u",
               rc, set->source, set->threads, set->processes, sent);
    }
    if (!rc) {
        have_previous = 1;
        current ^= 1;
    }
}

/* Never a realtime policy. The idle class starves behind a saturated guest and
 * produced no samples on the console, so use the lowest timeshare level (below
 * every default-priority thread); if even that is refused the thread keeps the
 * default timeshare priority. The outcome is logged at start. */
static const char *lower_priority(int *rc_out)
{
#ifdef __FreeBSD__
    struct rtprio low = { .type = RTP_PRIO_NORMAL, .prio = RTP_PRIO_MAX }, actual = {0};
    if (rtprio_thread(RTP_SET, 0, &low)) {
        *rc_out = errno ? errno : EPERM;
        return "default";
    }
    if (rtprio_thread(RTP_LOOKUP, 0, &actual) || actual.type != RTP_PRIO_NORMAL ||
        actual.prio != RTP_PRIO_MAX) {
        *rc_out = errno ? errno : EPERM;
        return "normal-unverified";
    }
    *rc_out = 0;
    return "normal-lowest";
#else
    *rc_out = 0;
    return "host-test"; /* no scheduling class to change */
#endif
}

static void *worker(void *unused)
{
    (void)unused;
#ifdef __FreeBSD__
    pthread_set_name_np(pthread_self(), "pf-hcpu");
#endif
    int rc;
    const char *priority = lower_priority(&rc);
    ps5log("pf hcpu start priority=%s rc=%d", priority, rc);
    struct timespec next;
    clock_gettime(CLOCK_MONOTONIC, &next);
    for (;;) {
        sample_set();
        if (ps5wl_heap_account_tick)
            ps5wl_heap_account_tick(ps5pf_now_ns());
        next.tv_sec += 1;
        struct timespec now;
        clock_gettime(CLOCK_MONOTONIC, &now);
        /* A slow or starved set must not trigger catch-up samples. */
        if (now.tv_sec > next.tv_sec ||
            (now.tv_sec == next.tv_sec && now.tv_nsec > next.tv_nsec))
            next = (struct timespec){ now.tv_sec + 1, now.tv_nsec };
        /* The console's kernel has no clock_nanosleep (ENOSYS, errno 78): the old absolute-time sleep ended this thread right after
         * "pf hcpu start" in every session, so the host never produced a clock, temperature or per-thread CPU sample.  Sleep to the
         * same absolute deadline with nanosleep, which the console implements. */
        int err = 0;
        for (;;) {
            clock_gettime(CLOCK_MONOTONIC, &now);
            const int64_t left = ((int64_t)next.tv_sec - (int64_t)now.tv_sec) * INT64_C(1000000000) +
                ((int64_t)next.tv_nsec - (int64_t)now.tv_nsec);
            if (left <= 0)
                break;
            const struct timespec delay = { (time_t)(left / INT64_C(1000000000)), (long)(left % INT64_C(1000000000)) };
            if (nanosleep(&delay, NULL) != 0 && errno != EINTR) {
                err = errno;
                break;
            }
        }
        if (err) {
            ps5log("pf hcpu stopped errno=%d", err);
            return NULL;
        }
    }
}

int hcpu_start(const struct hcpu_source *src)
{
    pthread_t thread;
    source = *src;
    const int rc = pthread_create(&thread, NULL, worker, NULL);
    if (!rc)
        pthread_detach(thread);
    return rc;
}
#endif
