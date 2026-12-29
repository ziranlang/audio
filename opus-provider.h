#ifndef ZIRAN_AUDIO_OPUS_PROVIDER_H
#define ZIRAN_AUDIO_OPUS_PROVIDER_H
#include <opus.h>

/* Application-thread state. Only numeric IDs cross the value service. */
typedef struct AudioEncoder {
  struct AudioEncoder *next;
  OpusEncoder *encoder;
  double id;
  int channels;
} AudioEncoder;

static int opus_integer(ZxValue v) {
  return v.type == ZX_NUMBER && v.number >= INT32_MIN && v.number <= INT32_MAX &&
         trunc(v.number) == v.number;
}

static ZxValue audio_encoder_create(AudioEncoder **head, double *next, ZxValue *args) {
  if (!opus_integer(args[1]) || !opus_integer(args[2]) || !opus_integer(args[3])) {
    return zx_number(OPUS_BAD_ARG);
  }
  AudioEncoder *s = malloc(sizeof *s);
  if (!s) {
    return zx_number(OPUS_ALLOC_FAIL);
  }
  int error;
  s->channels = (int)args[2].number;
  s->encoder = opus_encoder_create((int)args[1].number, s->channels,
                                   (int)args[3].number, &error);
  if (!s->encoder) {
    free(s);
    return zx_number(error);
  }
  s->id = ++*next;
  s->next = *head;
  *head = s;
  return zx_number(s->id);
}

static void audio_encoder_destroy(AudioEncoder **link) {
  AudioEncoder *s = *link;
  *link = s->next;
  opus_encoder_destroy(s->encoder);
  free(s);
}

static ZxValue audio_encode(ZxRuntime *r, AudioEncoder *s, ZxValue samples,
                            ZxValue capacity) {
  /* At most 120 ms of 48 kHz stereo and six 20 ms frames per packet. */
  float pcm[5760 * 2];
  unsigned char packet[6 * 1276];
  if (samples.type != ZX_ARRAY || !samples.heap->length ||
      samples.heap->length > sizeof pcm / sizeof *pcm ||
      samples.heap->length % s->channels || !opus_integer(capacity) ||
      capacity.number <= 0) {
    return zx_number(OPUS_BAD_ARG);
  }
  for (size_t i = 0; i < samples.heap->length; ++i) {
    ZxValue sample = samples.heap->items[i];
    if (sample.type != ZX_NUMBER) {
      return zx_number(OPUS_BAD_ARG);
    }
    pcm[i] = (float)sample.number;
  }
  int limit =
      capacity.number < sizeof packet ? (int)capacity.number : (int)sizeof packet;
  int n = opus_encode_float(s->encoder, pcm, (int)samples.heap->length / s->channels,
                            packet, limit);
  return n < 0 ? zx_number(n) : zx_byte_string(r, (const char *)packet, n);
}
#endif
