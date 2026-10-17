/* SPDX-License-Identifier: MIT
 * Single PA producer and foreground sceAudioOut consumer. SHM fd is passed
 * first via SCM_RIGHTS on the AF_UNIX stream; the socket lifetime owns ring.
 * Indices count complete grains, release/acquire publishes samples. */
#ifndef PS5WL_AUDIO_RING_H
#define PS5WL_AUDIO_RING_H
#include <stdint.h>
#include <stdatomic.h>
#ifndef PS5WL_AUDIO_SOCKET
#define PS5WL_AUDIO_SOCKET "/system_tmp/ps5wl-audio"
#endif
#define PS5WL_AUDIO_MAGIC UINT32_C(0x50534131)
#define PS5WL_AUDIO_RATE 48000
#define PS5WL_AUDIO_GRAIN 256
#define PS5WL_AUDIO_CHANNELS 2
#define PS5WL_AUDIO_SLOTS 16
#define PS5WL_AUDIO_RING_BYTES 32768
struct ps5wl_audio_ring {
    uint32_t magic, rate, grain, channels;
    _Atomic uint32_t write_seq;
    _Atomic uint32_t read_seq;
    int16_t samples[PS5WL_AUDIO_SLOTS][PS5WL_AUDIO_GRAIN * PS5WL_AUDIO_CHANNELS];
};
_Static_assert(sizeof(struct ps5wl_audio_ring) <= PS5WL_AUDIO_RING_BYTES, "audio ring fits SHM mapping");
#endif
