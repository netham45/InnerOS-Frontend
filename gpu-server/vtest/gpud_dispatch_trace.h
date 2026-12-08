#ifndef GPUD_DISPATCH_TRACE_H
#define GPUD_DISPATCH_TRACE_H

#include "pf.h"

#if PS5WL_PF
#include <pthread.h>
#include <stdbool.h>
#include <stdatomic.h>
#include <stddef.h>

#if defined(PS5WL_PS5) || defined(__FreeBSD__)
#include <pthread_np.h>
#endif
enum {
#define PF_KIND(name, value, layout) name = value,
#include "pf_kinds_gpud.h"
#undef PF_KIND
};

enum gpud_pf_lock_id {
    GPUD_LOCK_CLIENT = 1, GPUD_LOCK_OWNER, GPUD_LOCK_IDLE, GPUD_LOCK_VIRGL,
    GPUD_LOCK_BLOB, GPUD_LOCK_IO, GPUD_LOCK_REGISTRY, GPUD_LOCK_FENCE,
    GPUD_LOCK_CONTROL, GPUD_LOCK_CLIENTS, GPUD_LOCK_METRICS_BLOB, GPUD_LOCK_COUNT
};

struct gpud_pf_lock_span { uint64_t start, acquired, key, subject; };
struct gpud_pf_thread {
    uint64_t request;
    uint32_t tid;
    struct gpud_pf_lock_span locks[GPUD_LOCK_COUNT];
};
extern pthread_key_t gpud_pf_key;
extern atomic_bool gpud_pf_key_ready;
void gpud_pf_initialize(void);
struct gpud_pf_thread *gpud_pf_thread_start(void);

static inline struct gpud_pf_thread *gpud_pf_thread_state(void)
{
    return atomic_load_explicit(&gpud_pf_key_ready, memory_order_acquire) ?
           pthread_getspecific(gpud_pf_key) : NULL;
}

static inline uint64_t gpud_pf_request(void)
{
    const struct gpud_pf_thread *state = gpud_pf_thread_state();
    return state ? state->request : 0;
}

static inline uint32_t gpud_pf_current_tid(void)
{
#if defined(PS5WL_PS5) || defined(__FreeBSD__)
    /* libthr provides the kernel TID from the current pthread, without a syscall. */
    return (uint32_t)pthread_getthreadid_np();
#else
    const struct gpud_pf_thread *state = gpud_pf_thread_state();
    return state ? state->tid : 0;
#endif
}

static inline uint64_t gpud_pf_pair(uint32_t hi, uint32_t lo)
{
    return ((uint64_t)hi << 32) | lo;
}

static inline uint64_t gpud_pf_begin(void)
{
    const uint64_t tsc = ps5pf_tsc();
    return ps5pf_on_tsc(tsc) ? ps5pf_ns_from_tsc(tsc) : 0;
}

static inline int gpud_pf_same_window(uint64_t start, uint64_t end)
{
    return start && end >= start && ps5pf_sample_contains(start) && ps5pf_sample_contains(end);
}

#define GPUD_PF_START(var) const uint64_t var = gpud_pf_begin()
#define GPUD_PF_END(kind, start, a, b, c) do { \
    if (start) ps5pf_rec(kind, gpud_pf_current_tid(), start, ps5pf_now_ns(), a, b, c); \
} while (0)
#define GPUD_PF_MARK(kind, at, a, b, c) do { \
    if (at) ps5pf_rec(kind, gpud_pf_current_tid(), at, at, a, b, c); \
} while (0)

/* PS5's emulated TLS can allocate and lock on first access. The pthread
 * key is created at gpud init, and a missing thread state is never
 * registered by an event hook. */
static inline struct gpud_pf_lock_span *gpud_pf_lock_prepare(enum gpud_pf_lock_id id,
                                                             uint32_t subject, uint64_t start)
{
    if (!start) return NULL;
    struct gpud_pf_thread *state = gpud_pf_thread_state();
    if (!state) return NULL;
    struct gpud_pf_lock_span *s = &state->locks[id];
    s->start = start;
    s->key = state->request;
    s->subject = gpud_pf_pair(id, subject);
    return s;
}

static inline void gpud_pf_lock_acquired(struct gpud_pf_lock_span *s)
{
    if (s) s->acquired = ps5pf_now_ns();
}

static inline struct gpud_pf_lock_span *gpud_pf_lock_held(enum gpud_pf_lock_id id)
{
    struct gpud_pf_thread *state = gpud_pf_thread_state();
    return state && state->locks[id].start ? &state->locks[id] : NULL;
}

static inline void gpud_pf_lock_record(struct gpud_pf_lock_span *s, uint64_t end)
{
    if (!s) return;
    ps5pf_rec(GPUD_LOCK, gpud_pf_current_tid(), s->start, end, s->key, s->subject, s->acquired);
    s->start = 0;
}

static inline void gpud_pf_mutex_lock(pthread_mutex_t *lock, enum gpud_pf_lock_id id, uint32_t subject)
{
    struct gpud_pf_lock_span *span = gpud_pf_lock_prepare(id, subject, gpud_pf_begin());
    pthread_mutex_lock(lock);
    gpud_pf_lock_acquired(span);
}

static inline void gpud_pf_mutex_unlock(pthread_mutex_t *lock, enum gpud_pf_lock_id id)
{
    struct gpud_pf_lock_span *span = gpud_pf_lock_held(id);
    const uint64_t end = span ? ps5pf_now_ns() : 0;
    pthread_mutex_unlock(lock);
    gpud_pf_lock_record(span, end);
}

#define GPUD_PF_LOCK(lock, id, subject) gpud_pf_mutex_lock(lock, id, subject)
#define GPUD_PF_UNLOCK(lock, id) gpud_pf_mutex_unlock(lock, id)
#else
#define GPUD_PF_START(var) ((void)0)
#define GPUD_PF_END(kind, start, a, b, c) ((void)0)
#define GPUD_PF_MARK(kind, at, a, b, c) ((void)0)
#define GPUD_PF_LOCK(lock, id, subject) pthread_mutex_lock(lock)
#define GPUD_PF_UNLOCK(lock, id) pthread_mutex_unlock(lock)
#endif

#endif
