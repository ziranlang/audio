#ifndef ZIRAN_AUDIO_OPUS_CLIENT_H
#define ZIRAN_AUDIO_OPUS_CLIENT_H
#include <stdint.h>
#include <stdlib.h>
#include <ziran_value.h>

typedef int32_t opus_int32;
#define OPUS_APPLICATION_VOIP 2048
#define OPUS_APPLICATION_AUDIO 2049
#define OPUS_APPLICATION_RESTRICTED_LOWDELAY 2051
#define OPUS_OK 0
#define OPUS_BAD_ARG -1
#define OPUS_BUFFER_TOO_SMALL -2
#define OPUS_INTERNAL_ERROR -3
#define OPUS_INVALID_PACKET -4
#define OPUS_UNIMPLEMENTED -5
#define OPUS_INVALID_STATE -6
#define OPUS_ALLOC_FAIL -7

typedef struct OpusEncoder {
  double id;
  int rate, channels;
} OpusEncoder;

static OpusEncoder *opus_encoder_create(opus_int32 rate, int channels, int application,
                                        int *error) {
  OpusEncoder *s = malloc(sizeof *s);
  int status = OPUS_ALLOC_FAIL;
  if (s) {
    zx_value request = zxv_list(__zxv_literal_string("opusCreate"), zxv_number(rate),
                                zxv_number(channels), zxv_number(application));
    zx_value result = zxv_call1(zxv_value_service("audio"), request);
    s->id = zxv_is_number(result) ? zxv_as_number(result) : OPUS_UNIMPLEMENTED;
    s->rate = rate;
    s->channels = channels;
    status = s->id > 0 ? OPUS_OK : (int)s->id;
    if (status != OPUS_OK) {
      free(s);
      s = NULL;
    }
  }
  if (error) {
    *error = status;
  }
  return s;
}

static void opus_encoder_destroy(OpusEncoder *s) {
  if (s) {
    zx_value request = zxv_list(__zxv_literal_string("opusDestroy"), zxv_number(s->id));
    zxv_call1(zxv_value_service("audio"), request);
    free(s);
  }
}

static opus_int32 opus_encode_float(OpusEncoder *s, const float *pcm, int frames,
                                    unsigned char *data, opus_int32 capacity) {
  if (!s) {
    return OPUS_INVALID_STATE;
  }
  /* Reject impossible durations before reading any caller memory. */
  if (!pcm || !data || capacity <= 0 || frames <= 0 || frames > s->rate * 120 / 1000) {
    return OPUS_BAD_ARG;
  }
  int ticks = frames * 400 / s->rate;
  if (ticks * s->rate != frames * 400 ||
      (ticks != 1 && ticks != 2 && ticks != 4 && ticks != 8 && ticks != 16 &&
       ticks != 24 && ticks != 32 && ticks != 40 && ticks != 48)) {
    return OPUS_BAD_ARG;
  }
  zx_value samples = zxv_array();
  for (int i = 0; i < frames * s->channels; ++i) {
    zxv_set(samples, zxv_number(i), zxv_number(pcm[i]));
  }
  zx_value request = zxv_list(__zxv_literal_string("opusEncode"), zxv_number(s->id),
                              samples, zxv_number(capacity));
  zx_value result = zxv_call1(zxv_value_service("audio"), request);
  if (zxv_is_number(result)) {
    return (int)zxv_as_number(result);
  }
  if (!zxv_is_string(result) || zxv_length(result) > capacity) {
    return OPUS_INTERNAL_ERROR;
  }
  int n = (int)zxv_length(result);
  for (int i = 0; i < n; ++i) {
    data[i] = (unsigned char)zxv_char_code(result, i);
  }
  return n;
}
#endif
