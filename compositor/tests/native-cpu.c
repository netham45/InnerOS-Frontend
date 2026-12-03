/* FreeBSD: cc -O2 -Wall -Wextra -Werror -pthread -Icommon/ps5log compositor/tests/native-cpu.c -o native-cpu && ./native-cpu */
#include <assert.h>
#include <pthread_np.h>
#include <stdarg.h>
#include <stdatomic.h>
#include <stdio.h>

#include "../src/backend/ps5/native_cpu.c"

static char report[4096];
static size_t written;

void ps5log(const char *fmt, ...)
{
    va_list args;
    va_start(args, fmt);
    int n = vsnprintf(report + written, sizeof(report) - written, fmt, args);
    va_end(args);
    assert(n >= 0 && (size_t)n + 1 < sizeof(report) - written);
    written += (size_t)n;
    report[written++] = '\n';
    report[written] = '\0';
}

static atomic_bool running, stop;

static void *spinner(void *unused)
{
    (void)unused;
    pthread_set_name_np(pthread_self(), "test-busy");
    atomic_store(&running, 1);
    while (!atomic_load(&stop))
        ;
    return NULL;
}

static void test_stride(void)
{
    const size_t stride = sizeof(struct kinfo_proc) + 8;
    records = calloc(3, stride);
    assert(records);
    struct kinfo_proc *p = (void *)records;
    *p = (struct kinfo_proc){.ki_structsize = stride, .ki_pid = 1, .ki_tid = 4,
        .ki_runtime = 100, .ki_numthreads = 2};
    struct kinfo_proc *q = (void *)(records + stride);
    *q = *p;
    q->ki_tid = 3;
    struct kinfo_proc *k = (void *)(records + 2 * stride);
    *k = *p;
    k->ki_pid = 2;
    k->ki_tid = 17;
    k->ki_numthreads = 1;
    memcpy(k->ki_comm, "lkl", sizeof("lkl"));
    unsigned n, own, core;
    assert(collect(stride, 1, samples[0], &n, &own, &core) == EPROTO);
    assert(collect(3 * stride - 1, 1, samples[0], &n, &own, &core) == EPROTO);
    assert(!collect(3 * stride, 1, samples[0], &n, &own, &core));
    assert(n == 3 && own == 2 && core == 1);
    assert(samples[0][0].tid == 3 && samples[0][2].tid == 17);
    free(records);
    records = NULL;
}

int main(void)
{
    test_stride();
    pthread_t busy;
    assert(!pthread_create(&busy, NULL, spinner, NULL));
    while (!atomic_load(&running))
        usleep(1000);
    sample_cpu();
    assert(strstr(report, "window_ms=0") && !strstr(report, "rank="));
    usleep(200000);
    sample_cpu();
    atomic_store(&stop, 1);
    assert(!pthread_join(busy, NULL));
    const char *top = strstr(report, "rank=1 group=frontend");
    assert(top && strstr(top, "name=test-busy"));
    const char *cpu = strstr(top, "runtime_us=");
    assert(cpu && strtoull(cpu + sizeof("runtime_us=") - 1, NULL, 10) >= 20000);
    fputs(report, stdout);
    free(records);
    return 0;
}
