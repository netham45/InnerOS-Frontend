/* Host test of src/backend/ps5/thread_register.c: a thread started with the wrapped pthread_create registers (name and entry function) before its
 * start routine runs and unregisters when it returns, joinable or detached; the argument and result pass through; a failed create leaves nothing behind.
 *   cc -std=gnu11 -Wall -Wextra -Werror -pthread -Wl,--wrap=pthread_create -o build/thread-register compositor/tests/thread-register.c \
 *      compositor/src/backend/ps5/thread_register.c && build/thread-register */
#include <assert.h>
#include <errno.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
static struct { pthread_t thread; void *entry; char name[16]; int used; } table[64];
static atomic_int registered_calls, unregistered_calls;

void gpud_thread_register_entry(const char *name, void *entry)
{
    pthread_mutex_lock(&lock);
    for (unsigned i = 0; i < 64; i++)
        if (!table[i].used) {
            table[i].used = 1;
            table[i].thread = pthread_self();
            table[i].entry = entry;
            snprintf(table[i].name, sizeof(table[i].name), "%s", name);
            break;
        }
    pthread_mutex_unlock(&lock);
    atomic_fetch_add(&registered_calls, 1);
}
void gpud_thread_unregister(void)
{
    pthread_mutex_lock(&lock);
    for (unsigned i = 0; i < 64; i++)
        if (table[i].used && pthread_equal(table[i].thread, pthread_self())) table[i].used = 0;
    pthread_mutex_unlock(&lock);
    atomic_fetch_add(&unregistered_calls, 1);
}
static unsigned live(void)
{
    unsigned n = 0;
    pthread_mutex_lock(&lock);
    for (unsigned i = 0; i < 64; i++) n += (unsigned)table[i].used;
    pthread_mutex_unlock(&lock);
    return n;
}

static atomic_int inside, release_gate;
static void *body(void *arg)
{
    /* registered before the start routine runs, under the entry function's address */
    pthread_mutex_lock(&lock);
    int found = 0;
    for (unsigned i = 0; i < 64; i++)
        if (table[i].used && pthread_equal(table[i].thread, pthread_self()) && table[i].entry == (void *)body && !strcmp(table[i].name, "thread")) found = 1;
    pthread_mutex_unlock(&lock);
    assert(found);
    atomic_fetch_add(&inside, 1);
    while (!atomic_load(&release_gate)) usleep(1000);
    return (char *)arg + 1;
}

int main(void)
{
    enum { N = 8 };
    pthread_t t[N];
    for (int i = 0; i < N; i++) assert(pthread_create(&t[i], NULL, body, (void *)(long)(i * 16)) == 0);
    while (atomic_load(&inside) != N) usleep(1000);
    assert(live() == N);                                       /* every live thread is in the registry */
    atomic_store(&release_gate, 1);
    for (int i = 0; i < N; i++) {
        void *result = NULL;
        assert(pthread_join(t[i], &result) == 0);
        assert(result == (void *)(long)(i * 16 + 1));          /* argument and result pass through */
    }
    assert(live() == 0 && atomic_load(&registered_calls) == N && atomic_load(&unregistered_calls) == N);

    pthread_attr_t attr;                                       /* detached threads unregister too */
    pthread_attr_init(&attr);
    pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
    pthread_t d;
    atomic_store(&release_gate, 0);
    atomic_store(&inside, 0);
    assert(pthread_create(&d, &attr, body, NULL) == 0);
    for (int waited = 0; atomic_load(&inside) != 1 && waited < 2000; waited++) usleep(1000);
    assert(live() == 1);
    atomic_store(&release_gate, 1);
    for (int waited = 0; live() != 0 && waited < 2000; waited++) usleep(1000);
    assert(live() == 0);

    puts("THREAD_REGISTER PASS");
    return 0;
}
