#ifndef GPUD_VTEST_H
#define GPUD_VTEST_H
int gpud_vtest_start(const char *path);
int gpud_vtest_shutdown(unsigned timeout_ms);
int gpud_vtest_drain(unsigned timeout_ms);
#if defined(PS5WL_GPUD_LOG_FWD) && PS5WL_GPUD_LOG_FWD
/* Default-off: on a vrend context error naming a resource, log what gpud knew about it. */
void gpud_resource_postmortem(const char *vrend_message);
#endif
#endif
