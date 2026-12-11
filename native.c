/*
 * The native audio service: decodes imported sounds once, mixes every
 * playing voice in its own thread and writes 48 kHz stereo float to
 * the platform's sound output (PulseAudio, or AAudio on Android). The output
 * stream opens on the first sound, so silent programs never touch audio.
 */
#include "protocol.h"
#include "stream-decode.h"
#include "upload.h"

#include "reader-native.h"
#include "services.h"
#include "zx/json.h"

#include <math.h>
#include <pthread.h>
#ifdef __ANDROID__
#include "android_sink.h"
#elif defined(_WIN32)
#include "windows_sink.h"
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
  FilesReader *reader;
  size_t stream_frames;
  int users;
  int loaded;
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
  AudioStream *decoder;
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
#if defined(__ANDROID__) || defined(_WIN32)
  Sink *stream;
#else
  pa_simple *stream;
#endif
  Voice *voices;
  int next_id;
  Sound *sounds;
  size_t sound_bytes;
  unsigned tick;
  AudioUploads uploads;
} Audio;

static size_t pcm_bytes(const AudioPcm *pcm) {
  return pcm->frames * AUDIO_CHANNELS * sizeof *pcm->samples;
}

static size_t sound_frames(const Sound *sound) {
  return sound->reader ? sound->stream_frames : sound->pcm.frames;
}

static void free_sound(Sound *sound) {
  files_reader_dispose(sound->reader);
  free(sound->pcm.samples);
  free(sound);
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
  audio_stream_close(voice->decoder);
  free(voice->parts);
  free(voice);
}

static size_t mix_part(Voice *voice, const Part *part, float *to, size_t count) {
  float decoded[BLOCK_FRAMES * AUDIO_CHANNELS];
  size_t first = part->first + voice->position;
  const float *from;
  if (part->sound->reader) {
    if (!voice->decoder) {
      voice->decoder = audio_stream_open(part->sound->reader);
      if (!voice->decoder || (first && !audio_stream_seek(voice->decoder, first))) {
        return SIZE_MAX;
      }
    }
    count = audio_stream_read(voice->decoder, decoded, count);
    if (audio_stream_failed(voice->decoder)) {
      return SIZE_MAX;
    }
    from = decoded;
  } else {
    from = part->sound->pcm.samples + first * AUDIO_CHANNELS;
  }
  for (size_t i = 0; i < count * AUDIO_CHANNELS; i++) {
    to[i] += from[i] * voice->volume;
  }
  return count;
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
      int eof = 0;
      if (count && part->sound) {
        size_t mixed = mix_part(voice, part, block + done * AUDIO_CHANNELS, count);
        if (mixed == SIZE_MAX || (!mixed && !voice->position)) {
          ended = 1;
          break;
        }
        eof = mixed < count;
        count = mixed;
      }
      voice->position += count;
      done += count;
      if (eof || voice->position >= part->frames) {
        voice->position = 0;
        voice->part++;
        if (voice->part == voice->part_count) {
          voice->part = 0;
          ended = !voice->loop;
        }
        if (voice->decoder && !ended && part == &voice->parts[voice->part]) {
          ended = !audio_stream_seek(voice->decoder, part->first);
        } else {
          audio_stream_close(voice->decoder);
          voice->decoder = NULL;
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

#if defined(__ANDROID__) || defined(_WIN32)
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
#if defined(__ANDROID__) || defined(_WIN32)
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
  audio->stream = pa_simple_new(NULL, NULL, PA_STREAM_PLAYBACK, NULL, "sound", &format,
                                NULL, &buffer, &error);
  if (!audio->stream) {
    fprintf(stderr, "audio: cannot open sound output: %s\n", pa_strerror(error));
    audio->broken = 1;
    return 0;
  }
#endif
  if (pthread_create(&audio->thread, NULL, mixer, audio)) {
#if defined(__ANDROID__) || defined(_WIN32)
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
      if (!(*at)->users && !(*at)->loaded &&
          (!oldest || (*at)->last_used < (*oldest)->last_used)) {
        oldest = at;
      }
    }
    if (!oldest) {
      return;
    }
    Sound *sound = *oldest;
    *oldest = sound->next;
    audio->sound_bytes -= pcm_bytes(&sound->pcm);
    free_sound(sound);
  }
}

/* The decoded sound for a resource; the caller holds the lock. */
static Sound *sound(Audio *audio, double index) {
  ZxProgram *program = &audio->runtime->program;
  if (!(index >= 0 && index <= UINT32_MAX && floor(index) == index)) {
    return NULL;
  }
  for (Sound *at = audio->sounds; at; at = at->next) {
    if (at->resource == (uint32_t)index) {
      at->last_used = ++audio->tick;
      return at;
    }
  }
  if (index >= program->resource_count) {
    return NULL;
  }
  const ZxResource *resource = &program->resources[(uint32_t)index];
  if (strncmp(resource->mime, "audio/", 6)) {
    return NULL;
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

/* Releasing a downloaded sound also stops voices using it. Static resources
   never pass through this path. IDs are never reused within a service. */
static void unload(Audio *audio, double id) {
  audio_upload_drop(audio_upload_find(&audio->uploads, id));
  for (Sound **at = &audio->sounds; *at; at = &(*at)->next) {
    Sound *decoded = *at;
    if (!decoded->loaded || decoded->resource != id) {
      continue;
    }
    for (Voice **voice = &audio->voices; *voice;) {
      int uses = 0;
      for (size_t i = 0; i < (*voice)->part_count; i++) {
        uses |= (*voice)->parts[i].sound == decoded;
      }
      if (uses) {
        finish(voice);
      } else {
        voice = &(*voice)->next;
      }
    }
    *at = decoded->next;
    audio->sound_bytes -= pcm_bytes(&decoded->pcm);
    free_sound(decoded);
    return;
  }
}

static void decode_upload(Audio *audio, AudioUpload *upload) {
  AudioPcm pcm = {0};
  if (!audio_decode_limited(upload->bytes, upload->size, &pcm,
                            CACHE_BYTES / (AUDIO_CHANNELS * sizeof(float))) ||
      !pcm.frames) {
    free(pcm.samples);
    return;
  }
  evict(audio, pcm_bytes(&pcm));
  if (pcm_bytes(&pcm) > CACHE_BYTES ||
      audio->sound_bytes > CACHE_BYTES - pcm_bytes(&pcm)) {
    free(pcm.samples);
    return;
  }
  Sound *decoded = calloc(1, sizeof *decoded);
  if (!decoded) {
    free(pcm.samples);
    return;
  }
  decoded->resource = upload->id;
  decoded->loaded = 1;
  decoded->pcm = pcm;
  decoded->last_used = ++audio->tick;
  decoded->next = audio->sounds;
  audio->sounds = decoded;
  audio->sound_bytes += pcm_bytes(&pcm);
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
  if (parts.type != ZX_ARRAY || !parts.heap->length ||
      parts.heap->length > AUDIO_MAX_PARTS) {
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
      if (silence > AUDIO_MAX_SILENCE) {
        return "request";
      }
      *part = (Part){NULL, 0, audio_frames(silence, AUDIO_MAX_SILENCE * AUDIO_RATE)};
    } else {
      Sound *decoded = sound(audio, number(field(runtime, item, "sound"), -1));
      if (!decoded) {
        return "sound";
      }
      double begin = number(field(runtime, item, "start"), 0);
      double length = number(field(runtime, item, "duration"), -1);
      size_t total = sound_frames(decoded);
      size_t first = audio_frames(begin, total);
      size_t frames = total - first;
      if (length >= 0) {
        frames = audio_frames(length, frames);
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
  if (is(op, "loadBegin")) {
    AudioUpload *upload =
        audio_upload_begin(&audio->uploads, number(field(runtime, request, "size"), 0));
    result = upload ? reply(runtime, "{\"id\":%.0f}", upload->id)
                    : zx_utf8(runtime, "{\"error\":\"load\"}");
  } else if (is(op, "loadChunk")) {
    AudioUpload *upload =
        audio_upload_find(&audio->uploads, number(field(runtime, request, "id"), 0));
    int ok = audio_upload_chunk(upload, number(field(runtime, request, "offset"), -1),
                                field(runtime, request, "bytes"));
    result = zx_utf8(runtime, ok ? "{\"ok\":true}" : "{\"error\":\"chunk\"}");
  } else if (is(op, "loadFinish")) {
    AudioUpload *upload =
        audio_upload_find(&audio->uploads, number(field(runtime, request, "id"), 0));
    if (!upload || upload->finished || upload->used != upload->size) {
      result = zx_utf8(runtime, "{\"error\":\"load\"}");
    } else {
      decode_upload(audio, upload);
      free(upload->bytes);
      upload->bytes = NULL;
      upload->finished = 1;
      result = zx_utf8(runtime, "{\"ok\":true}");
    }
  } else if (is(op, "loadPoll")) {
    double id = number(field(runtime, request, "id"), 0);
    AudioUpload *upload = audio_upload_find(&audio->uploads, id);
    Sound *decoded = id >= AUDIO_LOAD_ID_MIN ? sound(audio, id) : NULL;
    if (decoded && decoded->reader) {
      result = reply(runtime, "{\"sound\":%.0f}", id);
    } else if (!upload || !upload->finished) {
      result = zx_utf8(runtime, "{\"error\":\"load\"}");
    } else {
      result = decoded ? reply(runtime, "{\"sound\":%.0f}", id)
                       : zx_utf8(runtime, "{\"error\":\"decode\"}");
      audio_upload_drop(upload);
    }
  } else if (is(op, "unload")) {
    unload(audio, number(field(runtime, request, "id"), 0));
  } else if (is(op, "play") || is(op, "sequence")) {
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
        voice->parts[0] = (Part){decoded, 0, sound_frames(decoded)};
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
      voice->volume = (float)audio_volume(volume);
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
      (*at)->volume = (float)audio_volume(volume);
    }
  } else if (is(op, "duration")) {
    Sound *decoded = sound(audio, number(field(runtime, request, "sound"), -1));
    result = decoded ? reply(runtime, "{\"seconds\":%.6f}",
                             (double)sound_frames(decoded) / AUDIO_RATE)
                     : zx_utf8(runtime, "{\"error\":\"sound\"}");
  } else {
    result = zx_utf8(runtime, "{\"error\":\"request\"}");
  }
  pthread_mutex_unlock(&audio->lock);
  return result;
}

static ZxValue load_stream(ZxRuntime *runtime, void *state, ZxValue input) {
  (void)runtime;
  Audio *audio = state;
  FilesReader *reader = files_reader_clone(files_reader_from_value(input), NULL, 0);
  AudioStream *probe = audio_stream_open(reader);
  size_t frames = probe ? audio_frames(audio_stream_duration(probe), SIZE_MAX) : 0;
  audio_stream_close(probe);
  Sound *sound = frames ? calloc(1, sizeof *sound) : NULL;
  if (!sound) {
    files_reader_dispose(reader);
    return zx_void();
  }
  sound->reader = reader;
  sound->stream_frames = frames;
  sound->loaded = 1;
  pthread_mutex_lock(&audio->lock);
  if (audio->uploads.next == UINT32_MAX) {
    pthread_mutex_unlock(&audio->lock);
    free_sound(sound);
    return zx_void();
  }
  uint32_t id = sound->resource = ++audio->uploads.next;
  sound->next = audio->sounds;
  audio->sounds = sound;
  pthread_mutex_unlock(&audio->lock);
  return zx_number(id);
}

static void dispose(void *state) {
  Audio *audio = state;
  pthread_mutex_lock(&audio->lock);
  audio->closing = 1;
  pthread_cond_signal(&audio->wake);
  pthread_mutex_unlock(&audio->lock);
  if (audio->stream) {
    pthread_join(audio->thread, NULL);
#if defined(__ANDROID__) || defined(_WIN32)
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
    free_sound(audio->sounds);
    audio->sounds = next;
  }
  pthread_mutex_destroy(&audio->lock);
  pthread_cond_destroy(&audio->wake);
  audio_upload_dispose(&audio->uploads);
  free(audio);
}

void zx_audio_prepare(ZxRuntime *runtime, void *platform) {
  (void)platform;
  Audio *audio = calloc(1, sizeof *audio);
  if (!audio) {
    zx_error("cannot allocate audio state");
  }
  audio->runtime = runtime;
  audio->uploads.next = AUDIO_LOAD_ID_MIN - 1;
  pthread_mutex_init(&audio->lock, NULL);
  pthread_cond_init(&audio->wake, NULL);
  zx_register_service(runtime, "audio", call, audio, dispose);
  zx_register_value_service(runtime, "audio-stream", load_stream, audio, NULL);
}
