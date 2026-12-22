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

#include "mix-client.h"

#endif
