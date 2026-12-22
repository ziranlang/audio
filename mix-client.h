#ifndef ZIRAN_AUDIO_MIX_CLIENT_H
#define ZIRAN_AUDIO_MIX_CLIENT_H

#include <zx.h>
#include <stddef.h>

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
