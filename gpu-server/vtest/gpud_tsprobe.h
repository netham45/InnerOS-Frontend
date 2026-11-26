/* Default-off GPU timestamp probe (compile with PS5WL_GPUD_LOG_FWD=1, called once after vrend's renderer init).
 *
 * An app that steps its clock by GPU time (GL_TIMESTAMP, glQueryCounter, GL_TIME_ELAPSED) sees whatever Zink/RADV
 * return.  This asks the live GL context (vrend's ctx0 over Zink over RADV on the console) what the GPU clock does:
 *   - GL_QUERY_COUNTER_BITS (Zink: the queue's timestampValidBits; Zink masks every result with it, so 0 would
 *     read as constant 0),
 *   - GL_TIMESTAMP twice with a CPU-measured gap (must advance by about the gap),
 *   - two glQueryCounter writes with a real GPU round trip between (the delta must be positive and about the gap).
 * Pure function over resolved GL entry points so the host test can run it against any context. */
#ifndef PS5WL_GPUD_TSPROBE_H
#define PS5WL_GPUD_TSPROBE_H

#include <EGL/egl.h>
#include <stdint.h>
#include <stdio.h>
#include <time.h>

struct gpud_ts_result {
    int ok;                 /* all entry points resolved and no GL error */
    int counter_bits;       /* GL_QUERY_COUNTER_BITS */
    int64_t t0, t1;         /* GL_TIMESTAMP before / after */
    int64_t cpu_gap_ns;     /* CPU monotonic gap between the two */
    uint64_t q0, q1;        /* glQueryCounter results */
    int64_t q_cpu_gap_ns;
    unsigned gl_error;
    char text[480];
};

typedef unsigned (*gpud_ts_geterror)(void);
static inline void gpud_ts_sleep_ms(long ms)
{
    struct timespec t = {0, ms * 1000000L};
    nanosleep(&t, NULL);
}
static inline int64_t gpud_ts_mono_ns(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (int64_t)t.tv_sec * 1000000000ll + t.tv_nsec;
}

static inline void gpud_timestamp_probe(struct gpud_ts_result *r)
{
    typedef void (*get_queryiv_fn)(unsigned, unsigned, int *);
    typedef void (*get_int64v_fn)(unsigned, int64_t *);
    typedef void (*gen_queries_fn)(int, unsigned *);
    typedef void (*counter_fn)(unsigned, unsigned);
    typedef void (*get_obj_u64_fn)(unsigned, unsigned, uint64_t *);
    typedef void (*finish_fn)(void);
    get_queryiv_fn get_queryiv = (get_queryiv_fn)eglGetProcAddress("glGetQueryiv");
    get_int64v_fn get_int64v = (get_int64v_fn)eglGetProcAddress("glGetInteger64v");
    gen_queries_fn gen_queries = (gen_queries_fn)eglGetProcAddress("glGenQueries");
    counter_fn counter = (counter_fn)eglGetProcAddress("glQueryCounter");
    get_obj_u64_fn get_obj = (get_obj_u64_fn)eglGetProcAddress("glGetQueryObjectui64v");
    finish_fn finish = (finish_fn)eglGetProcAddress("glFinish");
    gpud_ts_geterror get_error = (gpud_ts_geterror)eglGetProcAddress("glGetError");
    enum { GL_TIMESTAMP_ = 0x8E28, GL_QUERY_COUNTER_BITS_ = 0x8864, GL_QUERY_RESULT_ = 0x8866 };
    *r = (struct gpud_ts_result){0};
    if (!get_queryiv || !get_int64v || !gen_queries || !counter || !get_obj || !finish || !get_error) {
        snprintf(r->text, sizeof(r->text), "gpud ts-probe: GL entry points missing (ARB_timer_query unavailable)");
        return;
    }
    get_error();
    get_queryiv(GL_TIMESTAMP_, GL_QUERY_COUNTER_BITS_, &r->counter_bits);
    int64_t c0 = gpud_ts_mono_ns();
    get_int64v(GL_TIMESTAMP_, &r->t0);
    gpud_ts_sleep_ms(20);
    get_int64v(GL_TIMESTAMP_, &r->t1);
    r->cpu_gap_ns = gpud_ts_mono_ns() - c0;
    unsigned q[2] = {0, 0};
    gen_queries(2, q);
    counter(q[0], GL_TIMESTAMP_);
    finish();
    int64_t d0 = gpud_ts_mono_ns();
    gpud_ts_sleep_ms(20);
    counter(q[1], GL_TIMESTAMP_);
    finish();
    r->q_cpu_gap_ns = gpud_ts_mono_ns() - d0;
    get_obj(q[0], GL_QUERY_RESULT_, &r->q0);
    get_obj(q[1], GL_QUERY_RESULT_, &r->q1);
    r->gl_error = get_error();
    r->ok = !r->gl_error;
    snprintf(r->text, sizeof(r->text),
             "gpud ts-probe: counter_bits=%d GL_TIMESTAMP t0=%lld t1=%lld delta=%lld ns (cpu gap %lld ns) | glQueryCounter q0=%llu q1=%llu delta=%lld ns (cpu gap %lld ns) gl_error=%#x",
             r->counter_bits, (long long)r->t0, (long long)r->t1, (long long)(r->t1 - r->t0), (long long)r->cpu_gap_ns,
             (unsigned long long)r->q0, (unsigned long long)r->q1, (long long)(r->q1 - r->q0),
             (long long)r->q_cpu_gap_ns, r->gl_error);
}

#endif
