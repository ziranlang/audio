/*
 * The native audio service: decodes imported sounds once, mixes every
 * playing voice in its own thread and writes 48 kHz stereo float to
 * the platform's sound output (PulseAudio, or AAudio on Android). The output
 * stream opens on the first sound, so silent programs never touch audio.
 */
#include "decode.h"

#include "services.h"
#include "zx/json.h"

#include <math.h>
#include <pthread.h>
#ifdef __ANDROID__
#include "android_sink.h"
#else
#include <pulse/error.h>
#include <pulse/simple.h>
#endif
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

/* A part of a voice: FRAMES frames of SOUND from FIRST, or silence. */
typedef struct {
  Sound *sound;
  size_t first, frames;
} Part;

typedef struct Voice {
  int id;
  Part *parts;
  size_t part_count, part, position;
  float volume;
  int loop, paused;
  struct Voice *next;
} Voice;

typedef struct {
  ZxRuntime *runtime;
  pthread_mutex_t lock;
  pthread_cond_t wake;
  pthread_t thread;
  int started, closing, broken;
#ifdef __ANDROID__
  Sink *stream;
#else
  pa_simple *stream;
#endif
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
  for (size_t i = 0; i < voice->part_count; i++) {
    if (voice->parts[i].sound) {
      voice->parts[i].sound->users--;
    }
  }
  free(voice->parts);
  free(voice);
}

static void mix_block(Audio *audio, float *block) {
  memset(block, 0, BLOCK_FRAMES * AUDIO_CHANNELS * sizeof *block);
  for (Voice **at = &audio->voices; *at;) {
    Voice *voice = *at;
    if (voice->paused) {
      at = &voice->next;
      continue;
    }
    size_t done = 0;
    int ended = 0;
    while (done < BLOCK_FRAMES && !ended) {
      const Part *part = &voice->parts[voice->part];
      size_t left = part->frames - voice->position;
      size_t count = left < BLOCK_FRAMES - done ? left : BLOCK_FRAMES - done;
      if (part->sound) {
        const float *from =
            part->sound->pcm.samples + (part->first + voice->position) * AUDIO_CHANNELS;
        float *to = block + done * AUDIO_CHANNELS;
        for (size_t i = 0; i < count * AUDIO_CHANNELS; i++) {
          to[i] += from[i] * voice->volume;
        }
      }
      voice->position += count;
      done += count;
      if (voice->position >= part->frames) {
        voice->position = 0;
        voice->part++;
        if (voice->part == voice->part_count) {
          voice->part = 0;
          ended = !voice->loop;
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

#ifdef __ANDROID__
    if (!sink_write(audio->stream, block, sizeof block / sizeof *block)) {
      fprintf(stderr, "audio: sound output failed\n");
#else
    int error = 0;
    if (pa_simple_write(audio->stream, block, sizeof block, &error) < 0) {
      fprintf(stderr, "audio: sound output failed: %s\n", pa_strerror(error));
#endif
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
#ifdef __ANDROID__
  const char *problem = NULL;
  audio->started = 1;
  if (!sink_open(&audio->stream, &problem)) {
    fprintf(stderr, "audio: cannot open sound output%s%s\n", problem ? ": " : "",
            problem ? problem : "");
    audio->broken = 1;
    return 0;
  }
#else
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
#endif
  if (pthread_create(&audio->thread, NULL, mixer, audio)) {
#ifdef __ANDROID__
    sink_close(audio->stream);
#else
    pa_simple_free(audio->stream);
#endif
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

/*
 * Fills VOICE from PARTS: {sound, start, duration} ranges in seconds, or
 * {silence} seconds; the caller holds the lock. Returns a problem or NULL.
 */
static const char *sequence(Audio *audio, ZxRuntime *runtime, ZxValue parts,
                            Voice *voice) {
  if (parts.type != ZX_ARRAY || !parts.heap->length || parts.heap->length > 256) {
    return "request";
  }
  voice->parts = calloc(parts.heap->length, sizeof *voice->parts);
  if (!voice->parts) {
    return "memory";
  }
  for (size_t i = 0; i < parts.heap->length; i++) {
    ZxValue item = parts.heap->items[i];
    double silence = number(field(runtime, item, "silence"), -1);
    Part *part = &voice->parts[voice->part_count];
    if (silence >= 0) {
      if (silence > 60) {
        return "request";
      }
      *part = (Part){NULL, 0, (size_t)(silence * AUDIO_RATE + 0.5)};
    } else {
      Sound *decoded = sound(audio, number(field(runtime, item, "sound"), -1));
      if (!decoded) {
        return "sound";
      }
      double begin = number(field(runtime, item, "start"), 0);
      double length = number(field(runtime, item, "duration"), -1);
      size_t first = begin > 0 ? (size_t)(begin * AUDIO_RATE + 0.5) : 0;
      if (first > decoded->pcm.frames) {
        first = decoded->pcm.frames;
      }
      size_t frames = decoded->pcm.frames - first;
      if (length >= 0 && (size_t)(length * AUDIO_RATE + 0.5) < frames) {
        frames = (size_t)(length * AUDIO_RATE + 0.5);
      }
      *part = (Part){decoded, first, frames};
      decoded->users++;
    }
    voice->part_count++;
  }
  for (size_t i = 0; i < voice->part_count; i++) {
    if (voice->parts[i].frames) {
      return NULL;
    }
  }
  return "request";
}

static ZxValue call(ZxRuntime *runtime, void *state, ZxValue input) {
  Audio *audio = state;
  if (input.type != ZX_STRING || input.heap->length > 65536) {
    return zx_utf8(runtime, "{\"error\":\"request\"}");
  }
  ZxValue parsed = zx_json_parse(runtime, input, 1);
  ZxValue request = field(runtime, parsed, "value");
  ZxValue op = field(runtime, request, "op");
  ZxValue result = zx_utf8(runtime, "{}");

  pthread_mutex_lock(&audio->lock);
  if (is(op, "play") || is(op, "sequence")) {
    double volume = number(field(runtime, request, "volume"), 1);
    int loop = field(runtime, request, "loop").type == ZX_BOOLEAN &&
               zx_truth(field(runtime, request, "loop"));
    Voice *voice = calloc(1, sizeof *voice);
    const char *problem = voice ? NULL : "memory";
    if (voice && is(op, "play")) {
      Sound *decoded = sound(audio, number(field(runtime, request, "sound"), -1));
      voice->parts = decoded ? calloc(1, sizeof *voice->parts) : NULL;
      if (!decoded) {
        problem = "sound";
      } else if (!voice->parts) {
        problem = "memory";
      } else {
        voice->parts[0] = (Part){decoded, 0, decoded->pcm.frames};
        voice->part_count = 1;
        decoded->users++;
      }
    } else if (voice) {
      problem = sequence(audio, runtime, field(runtime, request, "parts"), voice);
    }
    if (!problem && !start(audio)) {
      problem = "unavailable";
    }
    if (problem) {
      if (voice) {
        Voice *list = voice;
        voice->next = NULL;
        finish(&list);
      }
      char text[48];
      snprintf(text, sizeof text, "{\"error\":\"%s\"}", problem);
      result = zx_utf8(runtime, text);
    } else {
      voice->id = ++audio->next_id;
      voice->volume = (float)(volume < 0 ? 0 : volume > 4 ? 4 : volume);
      voice->loop = loop;
      voice->next = audio->voices;
      audio->voices = voice;
      pthread_cond_signal(&audio->wake);
      result = reply(runtime, "{\"id\":%.0f}", voice->id);
    }
  } else if (is(op, "stop")) {
    Voice **at = find(audio, number(field(runtime, request, "id"), -1));
    if (at) {
      finish(at);
    }
  } else if (is(op, "pause") || is(op, "resume")) {
    Voice **at = find(audio, number(field(runtime, request, "id"), -1));
    if (at) {
      (*at)->paused = is(op, "pause");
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
#ifdef __ANDROID__
    sink_close(audio->stream);
#else
    pa_simple_drain(audio->stream, NULL);
    pa_simple_free(audio->stream);
#endif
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
