#ifndef ZIRAN_AUDIO_WEB_PLAYBACK_H
#define ZIRAN_AUDIO_WEB_PLAYBACK_H

#include "zx/runtime.h"
#include <stdint.h>

#define AUDIO_WEB_MAX_ID 9007199254740991.0

typedef struct {
  ZxRuntime *runtime;
  ZxValue callback;
} WebAudio;

typedef struct {
  int64_t sound;
  uint32_t first, frames;
  int stream, whole;
} WebAudioClip;

typedef struct WebAudioVoice WebAudioVoice;

ZxValue zx_audio_web_effect(WebAudio, const char *, const double *, size_t);
int zx_audio_web_play(WebAudio, WebAudioVoice **, double, double volume, int loop,
                      int paused, const WebAudioClip *, size_t count);
void zx_audio_web_control(WebAudio, WebAudioVoice **, const char *, double, double);
int zx_audio_web_playing(WebAudioVoice *, double);
double zx_audio_web_tell(WebAudio, WebAudioVoice *, double);
int zx_audio_web_adjust(WebAudio, WebAudioVoice **, double, double, double, int);
int zx_audio_web_seek(WebAudio, WebAudioVoice **, double, double);
size_t zx_audio_web_active(WebAudioVoice *, double *, size_t);
int zx_audio_web_append(WebAudio, WebAudioVoice **, double, const WebAudioClip *,
                        size_t);
void zx_audio_web_ended(WebAudio, WebAudioVoice **, double, double, int failed);
void zx_audio_web_unload(WebAudio, WebAudioVoice **, uint32_t);
void zx_audio_web_refresh_sound(WebAudio, WebAudioVoice **, uint32_t);
void zx_audio_web_free_voices(WebAudioVoice *);

#endif
