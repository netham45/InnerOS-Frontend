#ifndef GPUD_LIMITS_H
#define GPUD_LIMITS_H
#include <stdbool.h>
#include <stdint.h>
bool gpud_is_wedged(void);
void gpud_mark_wedged(uint32_t ctx, const char *reason);
/* One plain log line (ps5log on the PS5, stderr elsewhere). */
void gpud_note(const char *format, ...) __attribute__((format(printf, 1, 2)));
#endif
