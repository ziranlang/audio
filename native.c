/*
 * The native audio service: decodes imported sounds once, mixes every
 * playing voice in its own thread and writes 48 kHz stereo float to
 * PulseAudio. The output stream opens on the first sound, so silent programs
 * never connect to the sound server.
 */
#include "decode.h"

#include "../host/services.h"
#include "../../src/zx/json.h"

#include <math.h>
#include <pthread.h>
#include <pulse/error.h>
#include <pulse/simple.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define BLOCK_FRAMES 480
#define CACHE_BYTES ((size_t)256 << 20)

typedef struct Sound {
  uint32_t resource;
  AudioPcm pcm;
  int users;
  unsigned last_used;
  struct Sound *next;
} Sound;

typedef struct Voice {
  int id;
  Sound *sound;
  size_t position;
  float volume;
  int loop;
  struct Voice *next;
} Voice;

typedef struct {
  ZxRuntime *runtime;
  pthread_mutex_t lock;
  pthread_cond_t wake;
  pthread_t thread;
  int started, closing, broken;
  pa_simple *stream;
  Voice *voices;
  int next_id;
  Sound *sounds;
  size_t sound_bytes;
  unsigned tick;
} Audio;

static size_t pcm_bytes(const AudioPcm *pcm) {
  return pcm->frames * AUDIO_CHANNELS * sizeof *pcm->samples;
}

/* Removes the voice at *AT; the caller holds the lock. */
static void finish(Voice **at) {
  Voice *voice = *at;
  *at = voice->next;
  voice->sound->users--;
  free(voice);
}

static void mix_block(Audio *audio, float *block) {
  memset(block, 0, BLOCK_FRAMES * AUDIO_CHANNELS * sizeof *block);
  for (Voice **at = &audio->voices; *at;) {
    Voice *voice = *at;
    const AudioPcm *pcm = &voice->sound->pcm;
    size_t done = 0;
    int ended = 0;
    while (done < BLOCK_FRAMES && !ended) {
      size_t left = pcm->frames - voice->position;
      size_t count = left < BLOCK_FRAMES - done ? left : BLOCK_FRAMES - done;
      const float *from = pcm->samples + voice->position * AUDIO_CHANNELS;
      float *to = block + done * AUDIO_CHANNELS;
      for (size_t i = 0; i < count * AUDIO_CHANNELS; i++) {
        to[i] += from[i] * voice->volume;
      }
      voice->position += count;
      done += count;
      if (voice->position >= pcm->frames) {
        if (voice->loop && pcm->frames) {
          voice->position = 0;
        } else {
          ended = 1;
        }
      }
    }
    if (ended) {
      finish(at);
    } else {
      at = &voice->next;
    }
  }
  for (size_t i = 0; i < BLOCK_FRAMES * AUDIO_CHANNELS; i++) {
    block[i] = block[i] > 1 ? 1 : block[i] < -1 ? -1 : block[i];
  }
}

static void *mixer(void *state) {
  Audio *audio = state;
  float block[BLOCK_FRAMES * AUDIO_CHANNELS];
  for (;;) {
    pthread_mutex_lock(&audio->lock);
    while (!audio->voices && !audio->closing) {
      pthread_cond_wait(&audio->wake, &audio->lock);
    }
    if (audio->closing) {
      pthread_mutex_unlock(&audio->lock);
      return NULL;
    }
    mix_block(audio, block);
    pthread_mutex_unlock(&audio->lock);

    int error = 0;
    if (pa_simple_write(audio->stream, block, sizeof block, &error) < 0) {
      fprintf(stderr, "audio: sound output failed: %s\n", pa_strerror(error));
      pthread_mutex_lock(&audio->lock);
      audio->broken = 1;
      while (audio->voices) {
        finish(&audio->voices);
      }
      pthread_mutex_unlock(&audio->lock);
      return NULL;
    }
  }
}

/* Opens the output on first use; the caller holds the lock. */
static int start(Audio *audio) {
  if (audio->started) {
    return !audio->broken;
  }
  static const pa_sample_spec format = {
      .format = PA_SAMPLE_FLOAT32LE, .rate = AUDIO_RATE, .channels = AUDIO_CHANNELS};
  uint32_t latency = (uint32_t)(AUDIO_RATE * AUDIO_CHANNELS * sizeof(float) / 20);
  pa_buffer_attr buffer = {.maxlength = (uint32_t)-1,
                           .tlength = latency,
                           .prebuf = (uint32_t)-1,
                           .minreq = (uint32_t)-1,
                           .fragsize = (uint32_t)-1};
  int error = 0;
  audio->started = 1;
  audio->stream = pa_simple_new(NULL, "Tao", PA_STREAM_PLAYBACK, NULL, "sound", &format,
                                NULL, &buffer, &error);
  if (!audio->stream) {
    fprintf(stderr, "audio: cannot open sound output: %s\n", pa_strerror(error));
    audio->broken = 1;
    return 0;
  }
  if (pthread_create(&audio->thread, NULL, mixer, audio)) {
    pa_simple_free(audio->stream);
    audio->stream = NULL;
    audio->broken = 1;
    return 0;
  }
  return 1;
}

static void evict(Audio *audio, size_t needed) {
  while (audio->sound_bytes + needed > CACHE_BYTES) {
    Sound **oldest = NULL;
    for (Sound **at = &audio->sounds; *at; at = &(*at)->next) {
      if (!(*at)->users && (!oldest || (*at)->last_used < (*oldest)->last_used)) {
        oldest = at;
      }
    }
    if (!oldest) {
      return;
    }
    Sound *sound = *oldest;
    *oldest = sound->next;
    audio->sound_bytes -= pcm_bytes(&sound->pcm);
    free(sound->pcm.samples);
    free(sound);
  }
}

/* The decoded sound for a resource; the caller holds the lock. */
static Sound *sound(Audio *audio, double index) {
  ZxProgram *program = &audio->runtime->program;
  if (!(index >= 0 && index < program->resource_count && floor(index) == index)) {
    return NULL;
  }
  const ZxResource *resource = &program->resources[(uint32_t)index];
  if (strncmp(resource->mime, "audio/", 6)) {
    return NULL;
  }
  for (Sound *at = audio->sounds; at; at = at->next) {
    if (at->resource == (uint32_t)index) {
      at->last_used = ++audio->tick;
      return at;
    }
  }
  AudioPcm pcm;
  if (!audio_decode(resource->bytes, resource->length, &pcm)) {
    return NULL;
  }
  evict(audio, pcm_bytes(&pcm));
  Sound *decoded = calloc(1, sizeof *decoded);
  if (!decoded) {
    free(pcm.samples);
    return NULL;
  }
  decoded->resource = (uint32_t)index;
  decoded->pcm = pcm;
  decoded->last_used = ++audio->tick;
  decoded->next = audio->sounds;
  audio->sounds = decoded;
  audio->sound_bytes += pcm_bytes(&pcm);
  return decoded;
}

static ZxValue field(ZxRuntime *runtime, ZxValue value, const char *name) {
  return value.type == ZX_OBJECT ? zx_get(runtime, value, zx_utf8(runtime, name))
                                 : zx_void();
}

static int is(ZxValue value, const char *expected) {
  if (value.type != ZX_STRING || value.heap->length != strlen(expected)) {
    return 0;
  }
  for (size_t i = 0; i < value.heap->length; i++) {
    if (value.heap->text[i] != (unsigned char)expected[i]) {
      return 0;
    }
  }
  return 1;
}

static double number(ZxValue value, double fallback) {
  return value.type == ZX_NUMBER && isfinite(value.number) ? value.number : fallback;
}

static Voice **find(Audio *audio, double id) {
  for (Voice **at = &audio->voices; *at; at = &(*at)->next) {
    if ((*at)->id == id) {
      return at;
    }
  }
  return NULL;
}

static ZxValue reply(ZxRuntime *runtime, const char *format, double value) {
  char text[96];
  snprintf(text, sizeof text, format, value);
  return zx_utf8(runtime, text);
}

static ZxValue call(ZxRuntime *runtime, void *state, ZxValue input) {
  Audio *audio = state;
  if (input.type != ZX_STRING || input.heap->length > 4096) {
    return zx_utf8(runtime, "{\"error\":\"request\"}");
  }
  ZxValue parsed = zx_json_parse(runtime, input, 1);
  ZxValue request = field(runtime, parsed, "value");
  ZxValue op = field(runtime, request, "op");
  ZxValue result = zx_utf8(runtime, "{}");

  pthread_mutex_lock(&audio->lock);
  if (is(op, "play")) {
    Sound *decoded = sound(audio, number(field(runtime, request, "sound"), -1));
    double volume = number(field(runtime, request, "volume"), 1);
    if (!decoded) {
      result = zx_utf8(runtime, "{\"error\":\"sound\"}");
    } else if (!start(audio)) {
      result = zx_utf8(runtime, "{\"error\":\"unavailable\"}");
    } else {
      Voice *voice = calloc(1, sizeof *voice);
      if (!voice) {
        result = zx_utf8(runtime, "{\"error\":\"memory\"}");
      } else {
        voice->id = ++audio->next_id;
        voice->sound = decoded;
        voice->volume = (float)(volume < 0 ? 0 : volume > 4 ? 4 : volume);
        voice->loop = field(runtime, request, "loop").type == ZX_BOOLEAN &&
                      zx_truth(field(runtime, request, "loop"));
        decoded->users++;
        voice->next = audio->voices;
        audio->voices = voice;
        pthread_cond_signal(&audio->wake);
        result = reply(runtime, "{\"id\":%.0f}", voice->id);
      }
    }
  } else if (is(op, "stop")) {
    Voice **at = find(audio, number(field(runtime, request, "id"), -1));
    if (at) {
      finish(at);
    }
  } else if (is(op, "stopAll")) {
    while (audio->voices) {
      finish(&audio->voices);
    }
  } else if (is(op, "playing")) {
    int playing = find(audio, number(field(runtime, request, "id"), -1)) != NULL;
    result = zx_utf8(runtime, playing ? "{\"playing\":true}" : "{\"playing\":false}");
  } else if (is(op, "volume")) {
    Voice **at = find(audio, number(field(runtime, request, "id"), -1));
    double volume = number(field(runtime, request, "volume"), 1);
    if (at) {
      (*at)->volume = (float)(volume < 0 ? 0 : volume > 4 ? 4 : volume);
    }
  } else if (is(op, "duration")) {
    Sound *decoded = sound(audio, number(field(runtime, request, "sound"), -1));
    result = decoded ? reply(runtime, "{\"seconds\":%.6f}",
                             (double)decoded->pcm.frames / AUDIO_RATE)
                     : zx_utf8(runtime, "{\"error\":\"sound\"}");
  } else {
    result = zx_utf8(runtime, "{\"error\":\"request\"}");
  }
  pthread_mutex_unlock(&audio->lock);
  return result;
}

static void dispose(void *state) {
  Audio *audio = state;
  pthread_mutex_lock(&audio->lock);
  audio->closing = 1;
  pthread_cond_signal(&audio->wake);
  pthread_mutex_unlock(&audio->lock);
  if (audio->stream) {
    pthread_join(audio->thread, NULL);
    pa_simple_drain(audio->stream, NULL);
    pa_simple_free(audio->stream);
  }
  while (audio->voices) {
    finish(&audio->voices);
  }
  while (audio->sounds) {
    Sound *next = audio->sounds->next;
    free(audio->sounds->pcm.samples);
    free(audio->sounds);
    audio->sounds = next;
  }
  pthread_mutex_destroy(&audio->lock);
  pthread_cond_destroy(&audio->wake);
  free(audio);
}

void zx_audio_prepare(ZxRuntime *runtime, void *platform) {
  (void)platform;
  Audio *audio = calloc(1, sizeof *audio);
  if (!audio) {
    zx_error("cannot allocate audio state");
  }
  audio->runtime = runtime;
  pthread_mutex_init(&audio->lock, NULL);
  pthread_cond_init(&audio->wake, NULL);
  zx_register_service(runtime, "audio", call, audio, dispose);
}
