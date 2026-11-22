#ifndef GPUD_VTEST_H
#define GPUD_VTEST_H
int gpud_vtest_start(const char *path);
int gpud_vtest_shutdown(unsigned timeout_ms);
int gpud_vtest_drain(unsigned timeout_ms);
/* Invoke only after vtest workers/vrend and vkr have fully drained. */
int gpud_vtest_release_staging_pool(void);
#endif
