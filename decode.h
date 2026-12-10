#ifndef ZIRAN_AUDIO_DECODE_H
#define ZIRAN_AUDIO_DECODE_H

#include <stddef.h>

/* Every decoded sound is 48 kHz interleaved stereo float, the mixer's format. */
#define AUDIO_RATE 48000
#define AUDIO_CHANNELS 2

typedef struct {
  float *samples;
  size_t frames;
} AudioPcm;

/*
 * Decodes Ogg Opus or RIFF WAV (8/16/24/32-bit PCM or 32-bit float, mono or
 * stereo, any rate) by content. Returns 0 for unsupported or invalid data.
 */
int audio_decode(const unsigned char *bytes, size_t length, AudioPcm *out);

/* Same format, rejecting a sound before its decoded allocation exceeds the limit. */
int audio_decode_limited(const unsigned char *bytes, size_t length, AudioPcm *out,
                         size_t max_frames);

#endif
