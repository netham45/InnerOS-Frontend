/* SPDX-License-Identifier: MIT */
#ifndef PS5WL_AUDIO_H
#define PS5WL_AUDIO_H
/* Start an embedded PA mainloop worker without waiting for initialization.
 * Its sink IO thread alone owns AudioOut, including Close; no Wayland callbacks.
 * Stop waits about 500 ms at most, retaining any stuck worker state until its
 * eventual exit or LoadExec. Start/stop are once-per-process and idempotent. */
int ps5wl_audio_start(void);
void ps5wl_audio_stop(void);
#endif
