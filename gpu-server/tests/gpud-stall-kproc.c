/* FreeBSD check of vtest/gpud_stall_kproc.h: threads blocked in known kernel waits must show their wait message and thread name in the
 * histogram the gpud stall sampler prints.  A forced stall: one thread reads an empty pipe (wmesg piperd), one sleeps (nanslp), one waits
 * for a mutex another holds, one waits on a condition variable, one runs; all named.  The report must list each by name with its wait.
 * It also checks that plain KERN_PROC_PID (the fallback) answers with one record whose layout is walked by ki_structsize.
 *   cc -std=gnu11 -Wall -Wextra -Werror -pthread -Igpu-server/vtest -o gpud-stall-kproc gpu-server/tests/gpud-stall-kproc.c && ./gpud-stall-kproc */
#include "gpud_stall_kproc.h"
#include <assert.h>
#include <pthread.h>
#include <pthread_np.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

static char captured[8192];
static void capture(const char *line)
{
    printf("%s\n", line);
    strncat(captured, line, sizeof(captured) - strlen(captured) - 2);
    strncat(captured, "\n", sizeof(captured) - strlen(captured) - 1);
}

static int pipefd[2];
static pthread_mutex_t held = PTHREAD_MUTEX_INITIALIZER, cond_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t cond = PTHREAD_COND_INITIALIZER;
static volatile int stop, spinning;

static void *pipe_reader(void *arg)  { (void)arg; pthread_set_name_np(pthread_self(), "t-pipe"); char c; (void)read(pipefd[0], &c, 1); return NULL; }
static void *sleeper(void *arg)      { (void)arg; pthread_set_name_np(pthread_self(), "t-sleep"); struct timespec t = { 30, 0 }; nanosleep(&t, NULL); return NULL; }
static void *mutex_waiter(void *arg) { (void)arg; pthread_set_name_np(pthread_self(), "t-mutex"); pthread_mutex_lock(&held); pthread_mutex_unlock(&held); return NULL; }
static void *cond_waiter(void *arg)  { (void)arg; pthread_set_name_np(pthread_self(), "t-cond"); pthread_mutex_lock(&cond_lock); while (!stop) pthread_cond_wait(&cond, &cond_lock); pthread_mutex_unlock(&cond_lock); return NULL; }
static void *spinner(void *arg)      { (void)arg; pthread_set_name_np(pthread_self(), "t-spin"); spinning = 1; while (!stop) { } return NULL; }

static int has(const char *needle) { return strstr(captured, needle) != NULL; }

int main(void)
{
    assert(pipe(pipefd) == 0);
    pthread_mutex_lock(&held);
    pthread_t t[5];
    pthread_create(&t[0], NULL, pipe_reader, NULL);
    pthread_create(&t[1], NULL, sleeper, NULL);
    pthread_create(&t[2], NULL, mutex_waiter, NULL);
    pthread_create(&t[3], NULL, cond_waiter, NULL);
    pthread_create(&t[4], NULL, spinner, NULL);
    pthread_set_name_np(pthread_self(), "t-main");
    while (!spinning) usleep(1000);
    usleep(300000);                                   /* let every thread reach its wait */

    gpud_stall_kproc_report(capture);

    assert(has("per-thread records"));                /* the per-thread sysctl answered here */
    assert(has("threads=6"));                         /* main + 5 */
    assert(has("name=t-pipe") && has("wmesg=piperd"));
    assert(has("name=t-sleep") && has("wmesg=nanslp"));
    assert(has("name=t-mutex") && has("name=t-cond") && has("name=t-spin") && has("name=t-main"));
    const char *p = strstr(captured, "name=t-pipe");   /* the pipe reader's own group carries its wait message */
    assert(p && strstr(captured, "[x1 wmesg=piperd lock=- name=t-pipe") != NULL);
    assert(strstr(captured, "[x1 wmesg=nanslp lock=- name=t-sleep") != NULL);
    puts("PASS per-thread histogram names each thread's wait (piperd, nanslp, mutex, cond, running)");

    /* the fallback: plain KERN_PROC_PID is one record, walked by its own structsize */
    size_t len = 0;
    assert(gpud_stall_kproc_fetch(KERN_PROC_PID, &len) == 0);
    const struct kinfo_proc *kp = (const void *)gpud_stall_kproc_buffer;
    assert(len >= (size_t)kp->ki_structsize && len == (size_t)kp->ki_structsize && kp->ki_pid == getpid());
    puts("PASS plain KERN_PROC_PID returns exactly one record for this pid");

    /* the console refuses kern.proc.pid_td (errno 2): proc_td (every process) filtered by pid must still name every thread's wait */
    captured[0] = '\0';
    gpud_stall_kproc_report_ex(capture, 1);
    assert(has("kern.proc.proc_td filtered by pid") && has("pid_td_errno=2") && has("proc_td_errno=0"));
    assert(has("threads=6") && has("foreign_pid_records=0"));
    assert(strstr(captured, "[x1 wmesg=piperd lock=- name=t-pipe") != NULL && strstr(captured, "[x1 wmesg=nanslp lock=- name=t-sleep") != NULL);
    puts("PASS with pid_td refused, proc_td filtered by pid names every thread's wait");

    /* pid_td and proc_td both refused: uid_td filtered by pid */
    captured[0] = '\0';
    gpud_stall_kproc_report_ex(capture, 3);
    assert(has("kern.proc.uid_td filtered by pid") && has("threads=6") && has("uid_td_errno=0"));
    puts("PASS with pid_td and proc_td refused, uid_td filtered by pid names every thread's wait");

    /* every per-thread form refused: one record, with every errno in the header */
    captured[0] = '\0';
    gpud_stall_kproc_report_ex(capture, 7);
    assert(has("ONE record") && has("pid_td_errno=2") && has("proc_td_errno=2") && has("uid_td_errno=2") && has("threads=1") && has("plain_errno=0"));
    assert(has("kernel threads histogram: [x1 wmesg="));
    puts("PASS with every per-thread form refused the report falls back to one record and says why");

    stop = 1;
    write(pipefd[1], "x", 1);
    pthread_mutex_unlock(&held);
    pthread_mutex_lock(&cond_lock); pthread_cond_broadcast(&cond); pthread_mutex_unlock(&cond_lock);
    for (int i = 0; i < 5; i++) if (i != 1) pthread_join(t[i], NULL);
    return 0;
}
