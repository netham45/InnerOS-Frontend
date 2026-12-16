/* Host test of gpu-server/core/gpud_threads.c: the live/created/peak counts per entry function and the log lines the host-memory sample prints.
 *   cc -std=gnu11 -Wall -Wextra -Werror -Igpu-server/include -o build/gpud-threads gpu-server/tests/gpud-threads.c gpu-server/core/gpud_threads.c -ldl -pthread && build/gpud-threads */
#include <assert.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>

static char captured[4096];
void ps5log(const char *fmt, ...)
{
    char line[900];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(line, sizeof(line), fmt, ap);
    va_end(ap);
    strncat(captured, line, sizeof(captured) - strlen(captured) - 2);
    strcat(captured, "\n");
}
void ps5wl_thread_event(int started, void *func);
void ps5wl_gpud_log_threads(void);

static void entry_a(void) {}
static void entry_b(void) {}

int main(void)
{
    for (int i = 0; i < 5; i++) ps5wl_thread_event(1, (void *)entry_a);
    for (int i = 0; i < 2; i++) ps5wl_thread_event(1, (void *)entry_b);
    for (int i = 0; i < 3; i++) ps5wl_thread_event(0, (void *)entry_a);
    ps5wl_gpud_log_threads();
    printf("%s", captured);
    assert(strstr(captured, "live=4 created=7 peak=7 entry_classes=2 unclassified=0"));
    assert(strstr(captured, "live=2 created=5 peak=5]"));      /* entry_a: 5 started, 3 ended */
    assert(strstr(captured, "live=2 created=2 peak=2]"));      /* entry_b */
    puts("PASS per-entry thread accounting");
    /* The watchdog calls it every 15 s: an unchanged process prints the summary only, a change brings the per-entry lines back. */
    captured[0] = '\0';
    ps5wl_gpud_log_threads();
    assert(strstr(captured, "live=4 created=7 peak=7"));
    assert(!strstr(captured, "threads by entry"));
    ps5wl_thread_event(1, (void *)entry_b);
    captured[0] = '\0';
    ps5wl_gpud_log_threads();
    assert(strstr(captured, "live=3 created=3 peak=3]"));
    for (int i = 0; i < 8; i++) {
        captured[0] = '\0';
        ps5wl_gpud_log_threads();
        assert(!strstr(captured, "threads by entry") == (i < 7));   /* forced again on the 8th quiet call */
    }
    puts("PASS unchanged census prints the summary only");
    return 0;
}
