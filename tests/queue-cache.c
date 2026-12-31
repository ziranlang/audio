/* A full cache drops sounds that nobody uses. The sounds of one queue request
   are in use from the moment they are decoded, also while the next one decodes.
   From the SDK, with build/libzx.a:
   cc -Isrc -Imodules/audio -Imodules/files -Imodules/host
     modules/audio/tests/queue-cache.c modules/audio/{decode,stream-decode}.c
     modules/files/{workspace,workspace-native,writer,writer-native}.c
     modules/json/host.c modules/host/services.c src/zx/context.c build/libzx.a
     $(pkg-config --cflags --libs opusfile opus ogg vorbisfile samplerate
       libpulse-simple sndfile) -lpthread -lm */
#include "../decode.h"
static int gated_decode(const unsigned char *, size_t, AudioPcm *, size_t);
#define audio_decode_limited gated_decode
#include "../native.c"
#undef audio_decode_limited
#include <assert.h>

enum { FRAMES = 480, WAV_BYTES = 44 + FRAMES * AUDIO_CHANNELS * 2 };

static void put(unsigned char *at, uint32_t value, int bytes) {
  for (int i = 0; i < bytes; i++) {
    at[i] = (unsigned char)(value >> (8 * i));
  }
}

static void wav(unsigned char bytes[WAV_BYTES]) {
  memset(bytes, 0, WAV_BYTES);
  memcpy(bytes, "RIFF", 4);
  put(bytes + 4, WAV_BYTES - 8, 4);
  memcpy(bytes + 8, "WAVEfmt ", 8);
  put(bytes + 16, 16, 4);
  put(bytes + 20, 1, 2);
  put(bytes + 22, AUDIO_CHANNELS, 2);
  put(bytes + 24, AUDIO_RATE, 4);
  put(bytes + 28, AUDIO_RATE * AUDIO_CHANNELS * 2, 4);
  put(bytes + 32, AUDIO_CHANNELS * 2, 2);
  put(bytes + 34, 16, 2);
  memcpy(bytes + 36, "data", 4);
  put(bytes + 40, WAV_BYTES - 44, 4);
}

static int cached(const Audio *audio, uint32_t resource, const Sound *wanted) {
  for (const Sound *at = audio->sounds; at; at = at->next) {
    if (at == wanted) {
      return at->resource == resource;
    }
  }
  return 0;
}

static int users(const Audio *audio) {
  int count = 0;
  for (const Sound *at = audio->sounds; at; at = at->next) {
    count += (int)at->users;
  }
  return count;
}

/* Chunks arrive as arrays of numbers or as text with one byte in each unit. */
static void chunks(ZxRuntime *r) {
  AudioUploads uploads = {0};
  AudioUpload *upload = audio_upload_begin(&uploads, 6);
  ZxValue items[] = {zx_number(1), zx_number(255)};
  assert(upload && audio_upload_chunk(r, upload, 0, zx_array(r, items, 2)));
  assert(!audio_upload_chunk(r, upload, 2, zx_utf8(r, "a\u0100")));
  assert(!audio_upload_chunk(r, upload, 2, zx_utf8(r, "")));
  assert(!audio_upload_chunk(r, upload, 2, zx_utf8(r, "abcde")));
  assert(!audio_upload_chunk(r, upload, 1, zx_utf8(r, "ab")));
  assert(upload->used == 2);
  assert(audio_upload_chunk(r, upload, 2, zx_utf8(r, "a\u00ff\nb")));
  assert(upload->used == 6 && !memcmp(upload->bytes, "\1\377a\377\nb", 6));
  audio_upload_dispose(&uploads);
}

/* Hold a real WAV decode outside the mixer lock until the caller cancels
 * and reuses the slot. An obsolete result must never become playable. */
static pthread_mutex_t gate = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t arrived = PTHREAD_COND_INITIALIZER;
static int waiting, proceed;

static int gated_decode(const unsigned char *bytes, size_t length, AudioPcm *out,
                        size_t limit) {
  pthread_mutex_lock(&gate);
  waiting = 1;
  pthread_cond_signal(&arrived);
  while (!proceed) {
    pthread_cond_wait(&arrived, &gate);
  }
  pthread_mutex_unlock(&gate);
  return audio_decode_limited(bytes, length, out, limit);
}

static uint32_t submit(Audio *audio, const unsigned char *bytes, size_t length) {
  pthread_mutex_lock(&audio->lock);
  AudioUpload *slot = audio_upload_begin(&audio->uploads, (double)length);
  assert(slot && !queue_upload(audio, slot));
  memcpy(slot->bytes, bytes, length);
  slot->used = length;
  uint32_t id = slot->id;
  assert(queue_upload(audio, slot) && !queue_upload(audio, slot));
  pthread_mutex_unlock(&audio->lock);
  return id;
}

static ZxValue poll_load(Audio *audio, uint32_t id) {
  ZxRuntime *r = audio->runtime;
  ZxValue input = reply(r, "{\"op\":\"loadPoll\",\"id\":%.0f}", (double)id);
  return call(r, audio, input);
}

static ZxValue completed(Audio *audio, uint32_t id) {
  for (int n = 0; n < 5000; n++) {
    ZxValue result = poll_load(audio, id);
    if (!is(result, "{\"pending\":true}")) {
      return result;
    }
    struct timespec delay = {0, 1000000};
    nanosleep(&delay, NULL);
  }
  assert(!"decode did not finish");
  return zx_void();
}

static void background_loads(ZxRuntime *r, const unsigned char *bytes) {
  Audio *audio = calloc(1, sizeof *audio);
  assert(audio);
  audio->runtime = r;
  audio->uploads.next = AUDIO_LOAD_ID_MIN - 1;
  pthread_mutex_init(&audio->lock, NULL);
  pthread_mutex_init(&audio->recorder.lock, NULL);
  pthread_cond_init(&audio->wake, NULL);
  pthread_cond_init(&audio->decode_wake, NULL);
  uint32_t first = submit(audio, bytes, WAV_BYTES);
  pthread_mutex_lock(&gate);
  while (!waiting) {
    pthread_cond_wait(&arrived, &gate);
  }
  assert(is(poll_load(audio, first), "{\"pending\":true}"));
  pthread_mutex_lock(&audio->lock);
  unload(audio, first);
  pthread_mutex_unlock(&audio->lock);
  uint32_t next = submit(audio, bytes, WAV_BYTES);
  uint32_t bad = submit(audio, bytes, 3);
  proceed = 1;
  pthread_cond_signal(&arrived);
  pthread_mutex_unlock(&gate);
  assert(is(completed(audio, next), "{\"sound\":2147483649}"));
  assert(is(completed(audio, bad), "{\"error\":\"decode\"}"));
  assert(is(poll_load(audio, first), "{\"error\":\"load\"}"));
  pthread_mutex_lock(&audio->lock);
  assert(!sound(audio, first) && sound(audio, next)->pcm.frames == FRAMES);
  unload(audio, next);
  assert(!audio->sounds && !audio->sound_bytes);
  pthread_mutex_unlock(&audio->lock);
  submit(audio, bytes, WAV_BYTES);
  dispose(audio);
}

int main(void) {
  unsigned char bytes[2][WAV_BYTES];
  ZxResource resources[2];
  memset(resources, 0, sizeof resources);
  for (int i = 0; i < 2; i++) {
    wav(bytes[i]);
    resources[i].bytes = bytes[i];
    resources[i].length = WAV_BYTES;
    resources[i].mime = "audio/wav";
  }
  ZxRuntime runtime = {0};
  runtime.program.resources = resources;
  runtime.program.resource_count = 2;
  static Audio audio;
  audio.runtime = &runtime;
  audio.sound_bytes = CACHE_BYTES;
  pthread_mutex_init(&audio.lock, NULL);
  pthread_cond_init(&audio.wake, NULL);
  Voice *voice = calloc(1, sizeof *voice);
  assert(voice);
  voice->id = 1;
  voice->queue = 1;
  audio.voices = voice;

  /* A request that fails leaves no sound in use. */
  call(&runtime, &audio,
       zx_utf8(&runtime, "{\"op\":\"queue\",\"id\":1,"
                         "\"parts\":[{\"sound\":0},{\"sound\":9}]}"));
  assert(!voice->part_count && !users(&audio));

  call(&runtime, &audio,
       zx_utf8(&runtime, "{\"op\":\"queue\",\"id\":1,"
                         "\"parts\":[{\"sound\":0},{\"silence\":1},{\"sound\":1}]}"));
  assert(voice->part_count == 3);
  /* The memory of a dropped sound can already hold the next one. */
  if (!cached(&audio, 0, voice->parts[0].sound) ||
      !cached(&audio, 1, voice->parts[2].sound)) {
    fprintf(stderr, "a queued sound was dropped while the next one decoded\n");
    return 1;
  }
  assert(users(&audio) == 2);
  finish(&audio.voices);
  assert(!users(&audio));
  while (audio.sounds) {
    Sound *next = audio.sounds->next;
    free_sound(audio.sounds);
    audio.sounds = next;
  }
  chunks(&runtime);
  background_loads(&runtime, bytes[0]);
  runtime.program.resources = NULL;
  runtime.program.resource_count = 0;
  zx_dispose(&runtime);
  puts("Queued sounds stay in the cache until their voice lets them go");
  return 0;
}
