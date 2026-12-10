#include "decode.h"

#include <limits.h>
#include <math.h>
#include <opusfile.h>
#include <samplerate.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#define OV_EXCLUDE_STATIC_CALLBACKS
#include <vorbis/vorbisfile.h>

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

typedef struct {
  const unsigned char *bytes;
  size_t length;
  size_t offset;
} VorbisInput;

static size_t vorbis_read(void *data, size_t size, size_t count, void *context) {
  VorbisInput *input = context;
  if (!size) {
    return 0;
  }
  size_t available = (input->length - input->offset) / size;
  if (count > available) {
    count = available;
  }
  memcpy(data, input->bytes + input->offset, count * size);
  input->offset += count * size;
  return count;
}

static int vorbis_seek(void *context, ogg_int64_t offset, int whence) {
  VorbisInput *input = context;
  ogg_int64_t base;
  switch (whence) {
  case SEEK_SET:
    base = 0;
    break;
  case SEEK_CUR:
    base = (ogg_int64_t)input->offset;
    break;
  case SEEK_END:
    base = (ogg_int64_t)input->length;
    break;
  default:
    return -1;
  }
  if (offset < -base || offset > (ogg_int64_t)input->length - base) {
    return -1;
  }
  input->offset = (size_t)(base + offset);
  return 0;
}

static long vorbis_tell(void *context) {
  VorbisInput *input = context;
  return (long)input->offset;
}

static long vorbis_rate(OggVorbis_File *file) {
  const vorbis_info *first = ov_info(file, 0);
  if (!first || first->rate < 1000 || first->rate > 384000) {
    return 0;
  }
  long rate = first->rate;
  long streams = ov_streams(file);
  for (int link = 0; link < streams; link++) {
    const vorbis_info *info = ov_info(file, link);
    if (!info || info->rate != rate || (info->channels != 1 && info->channels != 2)) {
      return 0;
    }
  }
  return rate;
}

static size_t vorbis_pcm(OggVorbis_File *file, long rate, ogg_int64_t total,
                         float *samples, size_t capacity) {
  double ratio = (double)AUDIO_RATE / rate;
  SRC_STATE *resampler = NULL;
  if (rate != AUDIO_RATE) {
    resampler = src_new(SRC_SINC_BEST_QUALITY, AUDIO_CHANNELS, NULL);
    if (!resampler) {
      return 0;
    }
  }
  float packet[4096 * AUDIO_CHANNELS];
  ogg_int64_t read_frames = 0;
  size_t written = 0;
  long count;
  int link;
  float **channels;
  while ((count = ov_read_float(file, &channels, 4096, &link)) > 0) {
    if (count > total - read_frames) {
      break;
    }
    int right = ov_info(file, link)->channels - 1;
    float *interleaved = resampler ? packet : samples + written * AUDIO_CHANNELS;
    for (long i = 0; i < count; i++) {
      float left_value = channels[0][i], right_value = channels[right][i];
      if (!isfinite(left_value) || !isfinite(right_value)) {
        src_delete(resampler);
        return 0;
      }
      interleaved[i * AUDIO_CHANNELS] = left_value;
      interleaved[i * AUDIO_CHANNELS + 1] = right_value;
    }
    read_frames += count;
    if (resampler) {
      SRC_DATA conversion = {.data_in = packet,
                             .data_out = samples + written * AUDIO_CHANNELS,
                             .input_frames = count,
                             .output_frames = (long)(capacity - written),
                             .src_ratio = ratio,
                             .end_of_input = read_frames == total};
      if (src_process(resampler, &conversion) ||
          conversion.input_frames_used != count) {
        src_delete(resampler);
        return 0;
      }
      written += (size_t)conversion.output_frames_gen;
    } else {
      written += (size_t)count;
    }
  }
  src_delete(resampler);
  return count == 0 && read_frames == total ? written : 0;
}

static int decode_vorbis(const unsigned char *bytes, size_t length, AudioPcm *out,
                         size_t max_frames) {
  if (length > LONG_MAX) {
    return 0;
  }
  VorbisInput input = {bytes, length, 0};
  ov_callbacks callbacks = {vorbis_read, vorbis_seek, NULL, vorbis_tell};
  OggVorbis_File file;
  if (ov_open_callbacks(&input, &file, NULL, 0, callbacks)) {
    return 0;
  }
  long rate = vorbis_rate(&file);
  ogg_int64_t total = ov_pcm_total(&file, -1);
  double target = rate > 0 ? ceil((double)total * AUDIO_RATE / rate) : 0;
  float *samples = NULL;
  size_t frames = 0;
  if (target > 0 && target <= (double)max_frames) {
    size_t capacity = (size_t)target;
    samples = malloc(capacity * AUDIO_CHANNELS * sizeof *samples);
    if (samples) {
      frames = vorbis_pcm(&file, rate, total, samples, capacity);
    }
  }
  ov_clear(&file);
  if (!frames) {
    free(samples);
    return 0;
  }
  *out = (AudioPcm){samples, frames};
  return 1;
}

static int ogg_vorbis(const unsigned char *bytes, size_t length) {
  static const char identification[] = "\001vorbis";
  if (length < 27 || !bytes[26]) {
    return 0;
  }
  size_t packet = 27 + bytes[26];
  size_t signature = sizeof identification - 1;
  return packet + signature <= length && bytes[27] >= signature &&
         !memcmp(bytes + packet, identification, signature);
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
    return ogg_vorbis(bytes, length) ? decode_vorbis(bytes, length, out, max_frames)
                                     : decode_opus(bytes, length, out, max_frames);
  }
  return decode_wav(bytes, length, out, max_frames);
}
