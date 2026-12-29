#include <opus/opus.h>
#include <stdio.h>

static float pcm[1920];
static unsigned char packet[1276];

static int encode(OpusEncoder *s, int frames, int limit) {
  packet[limit] = 99;
  int n = opus_encode_float(s, pcm, frames, packet, limit);
  if (n <= 0 || n > limit || packet[limit] != 99) {
    return 0;
  }
  printf("%d ", n);
  for (int i = 0; i < n; ++i) {
    printf("%02x", (unsigned)packet[i]);
  }
  puts("");
  return 1;
}

int main(void) {
  int error = 100;
  if (opus_encoder_create(44100, 1, OPUS_APPLICATION_VOIP, &error) ||
      error != OPUS_BAD_ARG || opus_encoder_create(48000, 3, 2048, NULL) ||
      opus_encoder_create(48000, 1, 0, &error) || error != OPUS_BAD_ARG) {
    return 1;
  }
  OpusEncoder *voice = opus_encoder_create(48000, 1, 2048, &error);
  if (!voice || error != OPUS_OK ||
      opus_encode_float(voice, pcm, 959, packet, 1275) != OPUS_BAD_ARG ||
      opus_encode_float(voice, pcm, 960, packet, 0) != OPUS_BAD_ARG) {
    return 2;
  }
  for (int i = 0; i < 1920; ++i) {
    pcm[i] = (float)((i * 37) % 256 - 128) / 256;
  }
  if (!encode(voice, 960, 1275) || !encode(voice, 960, 1275)) {
    return 3;
  }
  OpusEncoder *stereo = opus_encoder_create(48000, 2, OPUS_APPLICATION_AUDIO, NULL);
  if (!stereo || !encode(stereo, 960, 64)) {
    return 4;
  }
#ifdef ZIRAN_AUDIO_OPUS_CLIENT_H
  double closed = stereo->id;
#endif
  opus_encoder_destroy(stereo);
#ifdef ZIRAN_AUDIO_OPUS_CLIENT_H
  /* Replay a closed ID at the service boundary without touching freed memory. */
  zx_value request = zxv_list(__zxv_literal_string("opusDestroy"), zxv_number(closed));
  zx_value result = zxv_call1(zxv_value_service("audio"), request);
  if (!zxv_is_number(result) || zxv_as_number(result) != OPUS_INVALID_STATE) {
    return 6;
  }
#endif
  for (int i = 0; i < 960; ++i) {
    pcm[i] = 0;
  }
  OpusEncoder *fresh = opus_encoder_create(48000, 1, 2048, NULL);
  if (!fresh || !encode(fresh, 960, 1275) || !encode(voice, 960, 1275)) {
    return 5;
  }
  opus_encoder_destroy(voice);
  opus_encoder_destroy(fresh);
  puts("opus ok");
  return 0;
}
