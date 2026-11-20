/* SPDX-License-Identifier: MIT */
#ifndef PS5WL_AUDIO_H
#define PS5WL_AUDIO_H
/* Start and stop the embedded PulseAudio worker independently of guest startup. */
int ps5wl_audio_start(void);
void ps5wl_audio_stop(void);
#endif
