/* The host test's stand-in for Mesa's c11/threads.h (which needs Mesa's configuration defines): the part of C11 threads the stage pool and its test use, over pthreads exactly as
 * Mesa's c11/threads_posix.c does, so ThreadSanitizer sees ordinary pthread calls (it does not know the libc's own C11 threads). */
#ifndef STAGE_POOL_STUB_C11_THREADS_H
#define STAGE_POOL_STUB_C11_THREADS_H

#include <pthread.h>
#include <stdlib.h>

typedef pthread_t thrd_t;
typedef pthread_mutex_t mtx_t;
typedef pthread_cond_t cnd_t;
typedef pthread_once_t once_flag;
typedef int (*thrd_start_t)(void *);

enum { thrd_success = 0, thrd_error = 2 };
enum { mtx_plain = 0 };
#define ONCE_FLAG_INIT PTHREAD_ONCE_INIT

struct stub_thrd_start {
   thrd_start_t fn;
   void *arg;
};

static void *
stub_thrd_main(void *p)
{
   struct stub_thrd_start s = *(struct stub_thrd_start *)p;
   free(p);
   return (void *)(long)s.fn(s.arg);
}

static inline int
thrd_create(thrd_t *thr, thrd_start_t fn, void *arg)
{
   struct stub_thrd_start *s = malloc(sizeof(*s));
   if (!s)
      return thrd_error;
   s->fn = fn;
   s->arg = arg;
   if (pthread_create(thr, NULL, stub_thrd_main, s)) {
      free(s);
      return thrd_error;
   }
   return thrd_success;
}

static inline int thrd_detach(thrd_t thr) { return pthread_detach(thr) ? thrd_error : thrd_success; }
static inline int thrd_join(thrd_t thr, int *res) { void *r; if (pthread_join(thr, &r)) return thrd_error; if (res) *res = (int)(long)r; return thrd_success; }
static inline int mtx_init(mtx_t *m, int type) { (void)type; return pthread_mutex_init(m, NULL) ? thrd_error : thrd_success; }
static inline int mtx_lock(mtx_t *m) { return pthread_mutex_lock(m) ? thrd_error : thrd_success; }
static inline int mtx_unlock(mtx_t *m) { return pthread_mutex_unlock(m) ? thrd_error : thrd_success; }
static inline int cnd_init(cnd_t *c) { return pthread_cond_init(c, NULL) ? thrd_error : thrd_success; }
static inline void cnd_destroy(cnd_t *c) { pthread_cond_destroy(c); }
static inline int cnd_wait(cnd_t *c, mtx_t *m) { return pthread_cond_wait(c, m) ? thrd_error : thrd_success; }
static inline int cnd_signal(cnd_t *c) { return pthread_cond_signal(c) ? thrd_error : thrd_success; }
static inline void call_once(once_flag *flag, void (*fn)(void)) { pthread_once(flag, fn); }

#endif
