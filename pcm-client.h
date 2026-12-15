#ifndef ZIRAN_AUDIO_PCM_CLIENT_H
#define ZIRAN_AUDIO_PCM_CLIENT_H

#include <zx.h>
#include <stddef.h>

/* C99 callers share the real audio service with the TypeScript API. Request
 * fields follow README.md; failures remain explicit error objects. */
static zx_value zx_audio_request(zx_value request) {
  zx_value response = zxv_call1(zxv_service("audio"), zxv_json_stringify(request));
  zx_value parsed = zxv_json_parse_safe(response);
  return zxv_get(parsed, zxv_string("value"));
}

static zx_value zx_audio_command(const char *operation) {
  zx_value request = zxv_object();
  zxv_set(request, zxv_string("op"), zxv_string(operation));
  return request;
}

/* A stable sound ID owns zero-initialized interleaved stereo float PCM at
 * 48000 Hz. It stays valid until unload; failed allocations return zero. */
static double zx_audio_pcm_begin(size_t frames) {
  zx_value request = zx_audio_command("pcmBegin");
  zxv_set(request, zxv_string("frames"), zxv_number((double)frames));
  zx_value id = zxv_get(zx_audio_request(request), zxv_string("id"));
  return zxv_is_number(id) ? zxv_as_number(id) : 0;
}

/* Writes overwrite only the selected range. Bound each message to 1024 frames
 * and refresh active browser aliases after the last chunk, retaining cursors. */
static int zx_audio_pcm_write(double id, size_t offset, const float *samples,
                              size_t frames) {
  if (!samples || !frames) {
    return 0;
  }
  for (size_t at = 0; at < frames;) {
    size_t count = frames - at;
    if (count > 1024) {
      count = 1024;
    }
    zx_value values = zxv_array();
    for (size_t i = 0; i < count * 2; i++) {
      zxv_set(values, zxv_number((double)i), zxv_number(samples[at * 2 + i]));
    }
    zx_value request = zx_audio_command("pcmWrite");
    zxv_set(request, zxv_string("id"), zxv_number(id));
    zxv_set(request, zxv_string("offset"), zxv_number((double)(offset + at)));
    zxv_set(request, zxv_string("samples"), values);
    zxv_set(request, zxv_string("refresh"), zxv_boolean(at + count == frames));
    zx_value reply = zx_audio_request(request);
    if (!zxv_equal(zxv_get(reply, zxv_string("ok")), zxv_boolean(1))) {
      return 0;
    }
    at += count;
  }
  return 1;
}

static double zx_audio_pcm_create(const float *samples, size_t frames) {
  double id = zx_audio_pcm_begin(frames);
  if (id && !zx_audio_pcm_write(id, 0, samples, frames)) {
    zx_value request = zx_audio_command("unload");
    zxv_set(request, zxv_string("id"), zxv_number(id));
    zx_audio_request(request);
    return 0;
  }
  return id;
}

/* A single processor owns the final interleaved stereo mix. The browser
 * invokes it from a main-thread audio event. Other hosts hand the application
 * thread a bounded queue of blocks to process before the device deadline. */
typedef void (*zx_audio_mix_callback)(void *, unsigned int);
static zx_audio_mix_callback zx_audio_processor;

enum { ZX_AUDIO_MIX_FAILED = -1, ZX_AUDIO_MIX_POLL = 1, ZX_AUDIO_MIX_EVENT = 2 };

static int zx_audio_mix_mode;

static zx_value zx_audio_process_mix(zx_value block) {
  if (!zx_audio_processor || !zxv_is_array(block)) {
    return zxv_undefined();
  }
  int count = zxv_length(block) - 1;
  if (count <= 0 || count > 2048 || count % 2) {
    return zxv_undefined();
  }
  float samples[2048];
  for (int i = 0; i < count; i++) {
    samples[i] = (float)zxv_as_number(zxv_get(block, zxv_number(i + 1)));
  }
  zx_audio_processor(samples, (unsigned int)count / 2);
  for (int i = 0; i < count; i++) {
    zxv_set(block, zxv_number(i + 1), zxv_number(samples[i]));
  }
  return block;
}

static int zx_audio_mix_begin(zx_audio_mix_callback processor) {
  if (!processor || zx_audio_processor) {
    return 0;
  }
  zx_value start = zx_list("mixStart", zxv_callback(zx_audio_process_mix));
  zx_value mode = zxv_call1(zxv_value_service("audio"), start);
  if (!zxv_is_number(mode) || (zxv_as_number(mode) != ZX_AUDIO_MIX_POLL &&
                               zxv_as_number(mode) != ZX_AUDIO_MIX_EVENT)) {
    return 0;
  }
  zx_audio_processor = processor;
  zx_audio_mix_mode = (int)zxv_as_number(mode);
  return 1;
}

/* Report a failed block exactly once, on the application thread. */
static int zx_audio_mix_pump(void) {
  for (int i = 0; i < 4 && zx_audio_mix_mode == ZX_AUDIO_MIX_POLL; i++) {
    zx_value service = zxv_value_service("audio");
    zx_value block = zxv_call1(service, zx_list("mixRead"));
    if (!zxv_is_array(block)) {
      if (!zxv_truth(block)) {
        zx_audio_mix_mode = ZX_AUDIO_MIX_FAILED;
        return 0;
      }
      break;
    }
    zx_value processed = zx_audio_process_mix(block);
    if (zx_audio_mix_mode == ZX_AUDIO_MIX_POLL &&
        !zxv_truth(zxv_call1(service, zx_list("mixWrite", processed)))) {
      zxv_call1(service, zx_list("mixFail"));
      zx_audio_mix_mode = ZX_AUDIO_MIX_FAILED;
      return 0;
    }
  }
  return 1;
}

static int zx_audio_mix_end(void) {
  if (!zx_audio_processor) {
    return 1;
  }
  zx_value stopped = zxv_call1(zxv_value_service("audio"), zx_list("mixStop"));
  int reported = zx_audio_mix_mode == ZX_AUDIO_MIX_FAILED;
  zx_audio_mix_mode = 0;
  zx_audio_processor = NULL;
  return reported || zxv_truth(stopped);
}

#endif
