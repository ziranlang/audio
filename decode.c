#include "decode.h"

#include <opusfile.h>
#include <math.h>
#include <samplerate.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#define MAX_FRAMES (AUDIO_RATE * 60 * 30)

static int decode_opus(const unsigned char *bytes, size_t length, AudioPcm *out,
                       size_t max_frames) {
  int error = 0;
  OggOpusFile *file = op_open_memory(bytes, length, &error);
  if (!file) {
    return 0;
  }
  size_t capacity = AUDIO_RATE * 4, frames = 0;
  ogg_int64_t total = op_pcm_total(file, -1);
  if (total < 0 || (uint64_t)total > max_frames) {
    op_free(file);
    return 0;
  }
  if (total > 0) {
    capacity = (size_t)total;
  }
  if (capacity > max_frames) {
    capacity = max_frames;
  }
  float packet[5760 * AUDIO_CHANNELS];
  float *samples = malloc(capacity * AUDIO_CHANNELS * sizeof *samples);
  while (samples) {
    int read = op_read_float_stereo(file, packet, 5760 * AUDIO_CHANNELS);
    if (read < 0 || (size_t)read > max_frames - frames) {
      free(samples);
      samples = NULL;
      break;
    }
    if (read == 0) {
      break;
    }
    if (frames + (size_t)read > capacity) {
      size_t grown_capacity = capacity * 2;
      if (grown_capacity < frames + (size_t)read) {
        grown_capacity = frames + (size_t)read;
      }
      if (grown_capacity > max_frames) {
        grown_capacity = max_frames;
      }
      float *grown = realloc(samples, grown_capacity * AUDIO_CHANNELS * sizeof *grown);
      if (!grown) {
        free(samples);
        samples = NULL;
        break;
      }
      samples = grown;
      capacity = grown_capacity;
    }
    memcpy(samples + frames * AUDIO_CHANNELS, packet,
           (size_t)read * AUDIO_CHANNELS * sizeof *samples);
    frames += (size_t)read;
  }
  op_free(file);
  if (!samples || !frames) {
    free(samples);
    return 0;
  }
  out->samples = samples;
  out->frames = frames;
  return 1;
}

static uint32_t little32(const unsigned char *p) {
  return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 |
         (uint32_t)p[3] << 24;
}

static uint16_t little16(const unsigned char *p) {
  return (uint16_t)(p[0] | p[1] << 8);
}

static float sample(const unsigned char *p, int format, int bits) {
  if (format == 3) {
    float value;
    memcpy(&value, p, sizeof value);
    return value;
  }
  switch (bits) {
  case 8:
    return ((float)p[0] - 128.0f) / 128.0f;
  case 16:
    return (float)(int16_t)little16(p) / 32768.0f;
  case 24: {
    int32_t value =
        (int32_t)((uint32_t)p[0] << 8 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 24);
    return (float)(value >> 8) / 8388608.0f;
  }
  default:
    return (float)(int32_t)little32(p) / 2147483648.0f;
  }
}

static int decode_wav(const unsigned char *bytes, size_t length, AudioPcm *out,
                      size_t max_frames) {
  if (length < 12 || memcmp(bytes, "RIFF", 4) || memcmp(bytes + 8, "WAVE", 4)) {
    return 0;
  }
  int format = 0, channels = 0, bits = 0;
  uint32_t rate = 0;
  const unsigned char *data = NULL;
  size_t data_length = 0;
  for (size_t at = 12; at + 8 <= length;) {
    uint32_t size = little32(bytes + at + 4);
    if (size > length - at - 8) {
      size = (uint32_t)(length - at - 8);
    }
    const unsigned char *body = bytes + at + 8;
    if (!memcmp(bytes + at, "fmt ", 4) && size >= 16) {
      format = little16(body);
      channels = little16(body + 2);
      rate = little32(body + 4);
      bits = little16(body + 14);
      if (format == 0xfffe && size >= 26) {
        format = little16(body + 24);
      }
    } else if (!memcmp(bytes + at, "data", 4)) {
      data = body;
      data_length = size;
    }
    at += 8 + size + (size & 1);
  }
  int valid_pcm = format == 1 && (bits == 8 || bits == 16 || bits == 24 || bits == 32);
  int valid_float = format == 3 && bits == 32;
  if (!data || (!valid_pcm && !valid_float) || (channels != 1 && channels != 2) ||
      rate < 1000 || rate > 384000) {
    return 0;
  }
  size_t stride = (size_t)channels * (size_t)bits / 8;
  size_t frames = data_length / stride;
  if (!frames || frames > MAX_FRAMES) {
    return 0;
  }
  double ratio = (double)AUDIO_RATE / rate;
  double target = (double)frames * ratio;
  if (target > (double)max_frames) {
    return 0;
  }

  float *source = malloc(frames * AUDIO_CHANNELS * sizeof *source);
  if (!source) {
    return 0;
  }
  for (size_t frame = 0; frame < frames; frame++) {
    const unsigned char *p = data + frame * stride;
    float left = sample(p, format, bits);
    float right = channels == 2 ? sample(p + bits / 8, format, bits) : left;
    if (!isfinite(left) || !isfinite(right)) {
      free(source);
      return 0;
    }
    source[frame * 2] = left;
    source[frame * 2 + 1] = right;
  }
  if (rate == AUDIO_RATE) {
    out->samples = source;
    out->frames = frames;
    return 1;
  }

  size_t converted = (size_t)target + 16;
  if (converted > max_frames) {
    converted = max_frames;
  }
  float *samples = malloc(converted * AUDIO_CHANNELS * sizeof *samples);
  if (!samples) {
    free(source);
    return 0;
  }
  SRC_DATA conversion = {.data_in = source,
                         .data_out = samples,
                         .input_frames = (long)frames,
                         .output_frames = (long)converted,
                         .src_ratio = ratio};
  int failed = src_simple(&conversion, SRC_SINC_BEST_QUALITY, AUDIO_CHANNELS);
  free(source);
  if (failed) {
    free(samples);
    return 0;
  }
  out->samples = samples;
  out->frames = (size_t)conversion.output_frames_gen;
  return 1;
}

int audio_decode(const unsigned char *bytes, size_t length, AudioPcm *out) {
  return audio_decode_limited(bytes, length, out, MAX_FRAMES);
}

int audio_decode_limited(const unsigned char *bytes, size_t length, AudioPcm *out,
                         size_t max_frames) {
  if (!bytes || !out || !max_frames) {
    return 0;
  }
  if (max_frames > MAX_FRAMES) {
    max_frames = MAX_FRAMES;
  }
  if (length >= 4 && !memcmp(bytes, "OggS", 4)) {
    return decode_opus(bytes, length, out, max_frames);
  }
  return decode_wav(bytes, length, out, max_frames);
}
