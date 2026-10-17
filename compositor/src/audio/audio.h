/* SPDX-License-Identifier: MIT */
#ifndef PS5WL_AUDIO_H
#define PS5WL_AUDIO_H
/* Foreground output is isolated in a dedicated thread; no Wayland callbacks.
 * stop closes output and waits at most 500 ms, never delaying LoadExec. */
int ps5wl_audio_start(void);
void ps5wl_audio_stop(void);
/* Probe native socket; submit ELF to elfldr only when daemon is absent. */
int ps5wl_pulse_autostart(void);
#endif
