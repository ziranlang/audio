#ifndef ZIRAN_AUDIO_PROTOCOL_H
#define ZIRAN_AUDIO_PROTOCOL_H

#include "decode.h"

enum { AUDIO_MAX_PARTS = 256, AUDIO_MAX_SILENCE = 60 };

enum { AUDIO_PCM_CHUNK_FRAMES = 1024, AUDIO_PCM_MAX_FRAMES = (256 * 1024 * 1024) / 8 };

static inline double audio_volume(double volume) {
  return volume < 0 ? 0 : volume > 4 ? 4 : volume;
}

static inline size_t audio_frames(double seconds, size_t limit) {
  if (seconds <= 0) {
    return 0;
  }
  double frames = seconds * AUDIO_RATE + 0.5;
  return frames < (double)limit ? (size_t)frames : limit;
}

#endif
