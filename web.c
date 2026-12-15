#include "protocol.h"
#include "zx/json.h"
#include "upload.h"
#include "reader-native.h"
#include "web-playback.h"
#include "workspace.h"

#include <math.h>
#include <stdint.h>
#include <string.h>

typedef struct {
  FilesReader *reader;
  size_t size, offset;
  uint32_t id;
} StreamUpload;

enum { DECODED_BUDGET = 256 * 1024 * 1024, STREAM_LIMIT = 128 * 1024 * 1024 };

enum { RESOURCE_COLD = -1, RESOURCE_DECODING = -2 };

enum LoadState { LOAD_PENDING, LOAD_READY, LOAD_FAILED, LOAD_CONSUMED };

typedef struct WebSound {
  struct WebSound *next;
  uint32_t id, frames;
  int mutable_pcm;
  size_t encoded;
  enum LoadState state;
} WebSound;

typedef struct PendingVoice {
  struct PendingVoice *next;
  double id, volume, offset, rate;
  int paused, has_volume, loop;
  size_t length, wait_count;
  uint32_t waits[AUDIO_MAX_PARTS];
  uint16_t request[];
} PendingVoice;

typedef struct {
  AudioUploads uploads;
  StreamUpload streams[AUDIO_UPLOAD_SLOTS];
  int64_t *resources;
  size_t resource_count, embedded_count;
  size_t late_bytes, stream_bytes, downloaded_frames;
  WebSound *sounds;
  WebAudioVoice *voices;
  PendingVoice *pending;
  double next_voice;
  int closed;
} WebState;

static WebSound **sound_link(WebState *state, double id) {
  WebSound **link = &state->sounds;
  while (*link && (*link)->id != id) {
    link = &(*link)->next;
  }
  return link;
}

static PendingVoice **pending_link(WebState *state, double id) {
  PendingVoice **link = &state->pending;
  while (*link && (*link)->id != id) {
    link = &(*link)->next;
  }
  return link;
}

static void stream_drop(StreamUpload *stream) {
  if (stream) {
    files_reader_dispose(stream->reader);
    *stream = (StreamUpload){0};
  }
}

static StreamUpload *stream_find(WebState *state, double id) {
  for (size_t i = 0; i < AUDIO_UPLOAD_SLOTS; i++) {
    if (state->streams[i].id == id) {
      return &state->streams[i];
    }
  }
  return NULL;
}

static void dispose_state(WebState *state) {
  state->closed = 1;
  for (size_t i = 0; i < AUDIO_UPLOAD_SLOTS; i++) {
    stream_drop(&state->streams[i]);
  }
  audio_upload_dispose(&state->uploads);
  while (state->sounds) {
    WebSound *sound = state->sounds;
    state->sounds = sound->next;
    free(sound);
  }
  while (state->pending) {
    PendingVoice *voice = state->pending;
    state->pending = voice->next;
    free(voice);
  }
  zx_audio_web_free_voices(state->voices);
  state->voices = NULL;
  free(state->resources);
  state->resources = NULL;
  state->resource_count = 0;
}

static void dispose_uploads(void *data) {
  dispose_state(data);
  free(data);
}

static const ZxClass uploads_class = {.name = "audio uploads",
                                      .finalize = dispose_uploads};

static ZxValue field(ZxRuntime *runtime, ZxValue value, const char *key) {
  return value.type == ZX_OBJECT ? zx_get(runtime, value, zx_utf8(runtime, key))
                                 : zx_void();
}

static int is(ZxValue value, const char *text) {
  if (value.type != ZX_STRING || value.heap->length != strlen(text)) {
    return 0;
  }
  for (size_t i = 0; i < value.heap->length; i++) {
    if (value.heap->text[i] != (unsigned char)text[i]) {
      return 0;
    }
  }
  return 1;
}

static double number(ZxValue value, double initial) {
  return value.type == ZX_NUMBER && isfinite(value.number) ? value.number : initial;
}

static ZxValue error(ZxRuntime *runtime, const char *kind) {
  ZxValue key = zx_utf8(runtime, "error"), value = zx_utf8(runtime, kind);
  return zx_object(runtime, &key, &value, 1);
}

static ZxValue result(ZxRuntime *runtime, const char *name, ZxValue value) {
  ZxValue key = zx_utf8(runtime, name);
  return zx_object(runtime, &key, &value, 1);
}

static WebState *web_state(ZxValue self) {
  return zx_userdata_data(self.heap->items[0], &uploads_class);
}

static int64_t sound_frames(WebState *state, double index) {
  if (!(index >= 0 && index <= UINT32_MAX && floor(index) == index)) {
    return 0;
  }
  if (index >= AUDIO_LOAD_ID_MIN) {
    WebSound *sound = *sound_link(state, index);
    return sound ? sound->frames : 0;
  }
  return index < state->resource_count ? state->resources[(size_t)index] : 0;
}

/* These are the browser sink's sample ranges, already checked in the same
 * 48 kHz frame units used by the native playback engine. */
static ZxValue clip(ZxRuntime *runtime, double sound, size_t first, size_t frames) {
  ZxValue keys[] = {zx_utf8(runtime, "sound"), zx_utf8(runtime, "first"),
                    zx_utf8(runtime, "frames")};
  ZxValue values[] = {zx_number(sound), zx_number(first), zx_number(frames)};
  return zx_object(runtime, keys, values, 3);
}

static ZxValue prepare(ZxRuntime *runtime, ZxValue *sounds, size_t count,
                       int duration) {
  ZxValue keys[] = {zx_utf8(runtime, "op"), zx_utf8(runtime, "sounds"),
                    zx_utf8(runtime, "duration")};
  ZxValue values[] = {zx_utf8(runtime, "prepare"), zx_array(runtime, sounds, count),
                      zx_boolean(duration)};
  return zx_object(runtime, keys, values, 3);
}

static ZxValue play(ZxRuntime *runtime, WebState *state, ZxValue request,
                    int sequence) {
  ZxValue clips[AUDIO_MAX_PARTS];
  ZxValue waiting[AUDIO_MAX_PARTS];
  size_t used = 0, waiting_count = 0;
  if (!sequence) {
    double sound = number(field(runtime, request, "sound"), -1);
    int64_t frames = sound_frames(state, sound);
    if (!frames) {
      return error(runtime, "sound");
    }
    if (frames < 0) {
      waiting[waiting_count++] = zx_number(sound);
    } else {
      clips[used++] = clip(runtime, sound, 0, (size_t)frames);
    }
  } else {
    ZxValue parts = field(runtime, request, "parts");
    if (parts.type != ZX_ARRAY || !parts.heap->length ||
        parts.heap->length > AUDIO_MAX_PARTS) {
      return error(runtime, "request");
    }
    for (size_t i = 0; i < parts.heap->length; i++) {
      ZxValue part = parts.heap->items[i];
      double silence = number(field(runtime, part, "silence"), -1);
      double sound = -1;
      size_t first = 0, frames;
      if (silence >= 0) {
        if (silence > AUDIO_MAX_SILENCE) {
          return error(runtime, "request");
        }
        frames = audio_frames(silence, AUDIO_MAX_SILENCE * AUDIO_RATE);
      } else {
        sound = number(field(runtime, part, "sound"), -1);
        int64_t available = sound_frames(state, sound);
        if (!available) {
          return error(runtime, "sound");
        }
        if (available < 0) {
          waiting[waiting_count++] = zx_number(sound);
          continue;
        }
        frames = (size_t)available;
        first = audio_frames(number(field(runtime, part, "start"), 0), frames);
        frames -= first;
        double length = number(field(runtime, part, "duration"), -1);
        if (length >= 0) {
          frames = audio_frames(length, frames);
        }
      }
      if (frames) {
        clips[used++] = clip(runtime, sound, first, frames);
      }
    }
  }
  if (waiting_count) {
    return prepare(runtime, waiting, waiting_count, 0);
  }
  if (!used) {
    return error(runtime, "request");
  }
  ZxValue loop = field(runtime, request, "loop");
  ZxValue keys[] = {zx_utf8(runtime, "op"), zx_utf8(runtime, "clips"),
                    zx_utf8(runtime, "loop"), zx_utf8(runtime, "volume")};
  ZxValue values[] = {
      zx_utf8(runtime, "play"), zx_array(runtime, clips, used),
      zx_boolean(loop.type == ZX_BOOLEAN && loop.number != 0),
      zx_number(audio_volume(number(field(runtime, request, "volume"), 1)))};
  return zx_object(runtime, keys, values, 4);
}

static ZxValue validate(ZxRuntime *runtime, WebState *state, ZxValue input) {
  if (input.type != ZX_STRING || input.heap->length > 65536) {
    return error(runtime, "request");
  }
  ZxValue request = field(runtime, zx_json_parse(runtime, input, 1), "value");
  ZxValue operation = field(runtime, request, "op");
  AudioUploads *uploads = &state->uploads;
  if (is(operation, "loadBegin")) {
    AudioUpload *upload =
        audio_upload_begin(uploads, number(field(runtime, request, "size"), 0));
    if (!upload) {
      return error(runtime, "load");
    }
    ZxValue key = zx_utf8(runtime, "id"), value = zx_number(upload->id);
    return zx_object(runtime, &key, &value, 1);
  }
  if (is(operation, "loadChunk")) {
    AudioUpload *upload =
        audio_upload_find(uploads, number(field(runtime, request, "id"), 0));
    if (!audio_upload_chunk(upload, number(field(runtime, request, "offset"), -1),
                            field(runtime, request, "bytes"))) {
      return error(runtime, "chunk");
    }
    ZxValue key = zx_utf8(runtime, "ok"), value = zx_boolean(1);
    return zx_object(runtime, &key, &value, 1);
  }
  if (is(operation, "loadFinish")) {
    AudioUpload *upload =
        audio_upload_find(uploads, number(field(runtime, request, "id"), 0));
    if (!upload || upload->used != upload->size) {
      return error(runtime, "load");
    }
    upload->finished = 1;
    ZxValue keys[] = {zx_utf8(runtime, "op"), zx_utf8(runtime, "id"),
                      zx_utf8(runtime, "size")};
    ZxValue values[] = {zx_utf8(runtime, "decode"), zx_number(upload->id),
                        zx_number((double)upload->size)};
    return zx_object(runtime, keys, values, 3);
  }
  if (is(operation, "loadPoll") || is(operation, "unload")) {
    double id = number(field(runtime, request, "id"), 0);
    if (!(id >= AUDIO_LOAD_ID_MIN && id <= uploads->next && floor(id) == id)) {
      return error(runtime, "load");
    }
    if (is(operation, "unload")) {
      audio_upload_drop(audio_upload_find(uploads, id));
      stream_drop(stream_find(state, id));
    }
    ZxValue keys[] = {zx_utf8(runtime, "op"), zx_utf8(runtime, "id")};
    ZxValue values[] = {operation, zx_number(id)};
    return zx_object(runtime, keys, values, 2);
  }
  if (is(operation, "queue")) {
    ZxValue q = play(runtime, state, request, 1);
    if (is(field(runtime, q, "op"), "play")) {
      zx_set(runtime, q, zx_utf8(runtime, "op"), operation);
      zx_set(runtime, q, zx_utf8(runtime, "id"), field(runtime, request, "id"));
    } else if (is(field(runtime, q, "op"), "prepare")) {
      return error(runtime, "pending");
    }
    return q;
  }
  if (is(operation, "play") || is(operation, "sequence")) {
    ZxValue p =
        play(runtime, state, request,
             is(operation, "sequence") || zx_truth(field(runtime, request, "queue")));
    if (is(field(runtime, p, "op"), "play")) {
      zx_set(runtime, p, zx_utf8(runtime, "config"), input);
    }
    return p;
  }
  if (is(operation, "duration")) {
    ZxValue sound = field(runtime, request, "sound");
    int64_t frames = sound_frames(state, number(sound, -1));
    if (frames < 0) {
      return prepare(runtime, &sound, 1, 1);
    }
    if (!frames) {
      return error(runtime, "sound");
    }
    ZxValue key = zx_utf8(runtime, "seconds");
    ZxValue value = zx_number((double)frames / AUDIO_RATE);
    return zx_object(runtime, &key, &value, 1);
  }
  static const char *const extra[] = {"voiceState",
                                      "pauseAll",
                                      "activeCount",
                                      "seek",
                                      "tell",
                                      "listener",
                                      "listenerState",
                                      "distanceModel",
                                      "effectDefine",
                                      "effectRemove",
                                      "effectInfo",
                                      "effectList",
                                      "effectSupport",
                                      "devices",
                                      "recordStart",
                                      "recordStop",
                                      "recordState",
                                      "recordData",
                                      "recordConsume",
                                      "recordPause",
                                      "recordPermission",
                                      "deviceOpen",
                                      "deviceReady",
                                      "deviceClose",
                                      "masterVolume",
                                      "masterState",
                                      "pcmBegin",
                                      "pcmWrite",
                                      NULL};
  for (int i = 0; extra[i]; i++) {
    if (is(operation, extra[i])) {
      return request;
    }
  }
  if (is(operation, "stop") || is(operation, "pause") || is(operation, "resume") ||
      is(operation, "playing") || is(operation, "volume") || is(operation, "stopAll")) {
    ZxValue keys[] = {zx_utf8(runtime, "op"), zx_utf8(runtime, "id"),
                      zx_utf8(runtime, "volume")};
    ZxValue values[] = {
        operation, zx_number(number(field(runtime, request, "id"), 0)),
        zx_number(audio_volume(number(field(runtime, request, "volume"), 1)))};
    return zx_object(runtime, keys, values, 3);
  }
  return error(runtime, "request");
}

static double resource_index(ZxValue value) {
  double id = number(value, -1);
  return id >= 0 && id <= UINT32_MAX && floor(id) == id ? id : -1;
}

static void scan_resources(WebState *state, WebAudio host, ZxValue count_value) {
  double count = resource_index(count_value);
  if (count <= state->resource_count || count >= AUDIO_LOAD_ID_MIN || count < 0 ||
      count > SIZE_MAX / sizeof *state->resources) {
    return;
  }
  int64_t *resources = realloc(state->resources, (size_t)count * sizeof *resources);
  if (!resources) {
    zx_error("cannot allocate audio resources");
  }
  state->resources = resources;
  for (size_t i = state->resource_count; i < (size_t)count; i++) {
    double id = (double)i;
    ZxValue mime = zx_audio_web_effect(host, "resourceMime", &id, 1);
    resources[i] = is(mime, "audio/ogg") || is(mime, "audio/wav") ? RESOURCE_COLD : 0;
  }
  state->resource_count = (size_t)count;
}

static ZxValue warm(ZxRuntime *r, ZxValue self, const ZxValue *args, size_t count) {
  WebState *state = web_state(self);
  if (state->closed || count != 2 || args[0].type != ZX_FUNCTION) {
    return zx_array(r, NULL, 0);
  }
  scan_resources(state, (WebAudio){r, args[0]}, args[1]);
  state->embedded_count = state->resource_count;
  ZxValue ids = zx_array(r, NULL, 0);
  for (size_t i = 0; i < state->embedded_count; i++) {
    if (state->resources[i] == RESOURCE_COLD) {
      state->resources[i] = RESOURCE_DECODING;
      zx_set(r, ids, zx_number((double)ids.heap->length), zx_number((double)i));
    }
  }
  return ids;
}

static void prepare_resource(WebState *state, WebAudio host, double id) {
  if (id >= 0 && id < state->resource_count &&
      state->resources[(size_t)id] == RESOURCE_COLD) {
    state->resources[(size_t)id] = RESOURCE_DECODING;
    zx_audio_web_effect(host, "decodeResource", &id, 1);
  }
}

static int activate(WebState *state, WebAudio host, ZxValue plan, double id, int paused,
                    double volume) {
  ZxRuntime *r = host.runtime;
  ZxValue spans = field(r, plan, "clips");
  WebAudioClip clips[AUDIO_MAX_PARTS];
  for (size_t i = 0; i < spans.heap->length; i++) {
    ZxValue span = spans.heap->items[i];
    double sound_id = field(r, span, "sound").number;
    uint32_t first = (uint32_t)field(r, span, "first").number;
    uint32_t frames = (uint32_t)field(r, span, "frames").number;
    WebSound *sound =
        sound_id >= AUDIO_LOAD_ID_MIN ? *sound_link(state, sound_id) : NULL;
    clips[i] = (WebAudioClip){.sound = (int64_t)sound_id,
                              .first = first,
                              .frames = frames,
                              .stream = sound && sound->encoded,
                              .whole = sound && first == 0 && frames == sound->frames};
  }
  if (is(field(r, plan, "op"), "queue")) {
    return zx_audio_web_append(host, &state->voices, id, clips, spans.heap->length);
  }
  if (!zx_audio_web_play(host, &state->voices, id,
                         volume >= 0 ? volume : field(r, plan, "volume").number,
                         zx_truth(field(r, plan, "loop")), 1, clips,
                         spans.heap->length)) {
    return 0;
  }
  ZxValue config = field(r, plan, "config");
  if (config.type == ZX_STRING) {
    ZxValue rate =
        zx_call(r, host.callback,
                (ZxValue[]){zx_utf8(r, "configure"), zx_number(id), config}, 3);
    zx_audio_web_adjust(host, &state->voices, id, 0, number(rate, 1), -1);
  }
  if (!paused) {
    zx_audio_web_control(host, &state->voices, "resume", id, 0);
  }
  return paused || zx_audio_web_playing(state->voices, id);
}

static ZxValue prepare_voice(WebState *state, WebAudio host, ZxValue input,
                             ZxValue plan) {
  ZxRuntime *r = host.runtime;
  int duration = zx_truth(field(r, plan, "duration"));
  if (!duration && (state->next_voice == AUDIO_WEB_MAX_ID ||
                    !zx_truth(zx_audio_web_effect(host, "device", NULL, 0)))) {
    return error(r, "unavailable");
  }
  ZxValue sounds = field(r, plan, "sounds");
  for (size_t i = 0; i < sounds.heap->length; i++) {
    prepare_resource(state, host, sounds.heap->items[i].number);
  }
  if (duration) {
    return error(r, "sound");
  }
  size_t length = input.heap->length;
  PendingVoice *voice = calloc(1, sizeof *voice + length * sizeof *voice->request);
  if (!voice) {
    return error(r, "unavailable");
  }
  voice->loop = -1;
  voice->id = ++state->next_voice;
  voice->length = length;
  voice->wait_count = sounds.heap->length;
  memcpy(voice->request, input.heap->text, length * sizeof *voice->request);
  for (size_t i = 0; i < voice->wait_count; i++) {
    voice->waits[i] = (uint32_t)sounds.heap->items[i].number;
  }
  *pending_link(state, voice->id) = voice;
  return result(r, "id", zx_number(voice->id));
}

static void flush(WebState *state, WebAudio host) {
  ZxRuntime *r = host.runtime;
  PendingVoice **link = &state->pending;
  while (*link) {
    PendingVoice *voice = *link;
    size_t i = 0;
    while (i < voice->wait_count && state->resources[voice->waits[i]] >= 0) {
      i++;
    }
    if (i < voice->wait_count) {
      link = &voice->next;
      continue;
    }
    *link = voice->next;
    ZxValue plan = validate(r, state, zx_string(r, voice->request, voice->length));
    if (is(field(r, plan, "op"), "play")) {
      if (activate(state, host, plan, voice->id, 1,
                   voice->has_volume ? voice->volume : -1)) {
        zx_audio_web_adjust(host, &state->voices, voice->id, voice->offset, voice->rate,
                            voice->loop);
        if (!voice->paused) {
          zx_audio_web_control(host, &state->voices, "resume", voice->id, 0);
        }
      }
    }
    free(voice);
  }
}

static ZxValue control(WebState *state, WebAudio host, ZxValue plan, ZxValue op) {
  ZxRuntime *r = host.runtime;
  double id = field(r, plan, "id").number;
  double volume = field(r, plan, "volume").number;
  PendingVoice **link = pending_link(state, id), *pending = *link;
  if (is(op, "playing")) {
    return result(r, "playing",
                  zx_boolean(pending ? !pending->paused
                                     : zx_audio_web_playing(state->voices, id)));
  }
  if (is(op, "stopAll")) {
    while (state->pending) {
      PendingVoice *voice = state->pending;
      state->pending = voice->next;
      free(voice);
    }
  } else if (pending && is(op, "stop")) {
    *link = pending->next;
    free(pending);
  } else if (pending && is(op, "volume")) {
    pending->has_volume = 1;
    pending->volume = volume;
  } else if (pending) {
    pending->paused = is(op, "pause");
  }
  const char *name = is(op, "stopAll")  ? "stopAll"
                     : is(op, "stop")   ? "stop"
                     : is(op, "volume") ? "volume"
                     : is(op, "pause")  ? "pause"
                                        : "resume";
  zx_audio_web_control(host, &state->voices, name, id, volume);
  return zx_object(r, NULL, NULL, 0);
}

static void unload(WebState *state, WebAudio host, uint32_t id) {
  zx_audio_web_unload(host, &state->voices, id);
  WebSound **link = sound_link(state, id), *sound = *link;
  if (!sound) {
    return;
  }
  *link = sound->next;
  if (sound->encoded) {
    state->stream_bytes -= sound->encoded;
    zx_audio_web_effect(host, "dropStream", &(double){id}, 1);
  } else if (sound->frames) {
    state->downloaded_frames -= sound->frames;
    zx_audio_web_effect(host, "dropBuffer", &(double){id}, 1);
  }
  free(sound);
}

static WebSound *new_sound(WebState *state, uint32_t id, size_t encoded) {
  WebSound **link = sound_link(state, id);
  if (*link) {
    return NULL;
  }
  *link = calloc(1, sizeof **link);
  if (*link) {
    (*link)->id = id;
    (*link)->encoded = encoded;
  }
  return *link;
}

static ZxValue dispatch(WebState *state, WebAudio host, ZxValue request, ZxValue plan) {
  ZxRuntime *r = host.runtime;
  ZxValue op = field(r, plan, "op");
  if (op.type == ZX_VOID) {
    return plan;
  }
  if (is(op, "pcmBegin")) {
    double frames = number(field(r, plan, "frames"), 0);
    if (!(frames > 0 && frames <= AUDIO_PCM_MAX_FRAMES && frames == floor(frames)) ||
        frames > DECODED_BUDGET / 8 - state->downloaded_frames ||
        state->uploads.next == UINT32_MAX) {
      return error(r, "pcm");
    }
    uint32_t id = ++state->uploads.next;
    WebSound *sound = new_sound(state, id, 0);
    if (!sound) {
      return error(r, "memory");
    }
    if (!zx_truth(zx_audio_web_effect(host, "pcmBegin", (double[]){id, frames}, 2))) {
      unload(state, host, id);
      return error(r, "pcm");
    }
    sound->frames = (uint32_t)frames;
    sound->mutable_pcm = 1;
    sound->state = LOAD_CONSUMED;
    state->downloaded_frames += sound->frames;
    return result(r, "id", zx_number(id));
  }
  if (is(op, "pcmWrite")) {
    double id = resource_index(field(r, plan, "id"));
    WebSound *sound = *sound_link(state, id);
    double offset = number(field(r, plan, "offset"), -1);
    ZxValue samples = field(r, plan, "samples");
    size_t count = samples.type == ZX_ARRAY ? samples.heap->length : 0;
    int valid = sound && sound->mutable_pcm && count && count % 2 == 0 &&
                count <= AUDIO_PCM_CHUNK_FRAMES * AUDIO_CHANNELS && offset >= 0 &&
                offset == floor(offset) && offset <= sound->frames &&
                count / AUDIO_CHANNELS <= sound->frames - (size_t)offset;
    for (size_t i = 0; valid && i < count; i++) {
      ZxValue sample = samples.heap->items[i];
      valid = sample.type == ZX_NUMBER && isfinite(sample.number) &&
              fabs(sample.number) <= 3.4028234663852886e38;
    }
    if (!valid ||
        !zx_truth(zx_call(r, host.callback,
                          (ZxValue[]){zx_utf8(r, "pcmWrite"), zx_number(id), request},
                          3))) {
      return error(r, "pcm");
    }
    ZxValue refresh = field(r, plan, "refresh");
    if (refresh.type != ZX_BOOLEAN || zx_truth(refresh)) {
      zx_audio_web_refresh_sound(host, &state->voices, (uint32_t)id);
    }
    return result(r, "ok", zx_boolean(1));
  }
  if (is(op, "deviceClose")) {
    control(state, host, zx_object(r, NULL, NULL, 0), zx_utf8(r, "stopAll"));
  }
  if (is(op, "prepare")) {
    return prepare_voice(state, host, request, plan);
  }
  if (is(op, "play")) {
    if (state->next_voice == AUDIO_WEB_MAX_ID ||
        !activate(state, host, plan, ++state->next_voice,
                  zx_truth(field(r, zx_json_parse(r, request, 0), "paused")), -1)) {
      return error(r, "unavailable");
    }
    return result(r, "id", zx_number(state->next_voice));
  }
  double id = number(field(r, plan, "id"), 0);
  if (is(op, "activeCount") || is(op, "pauseAll")) {
    size_t n = zx_audio_web_active(state->voices, NULL, 0);
    for (PendingVoice *p = state->pending; p; p = p->next) {
      n += !p->paused;
    }
    if (is(op, "activeCount")) {
      return result(r, "count", zx_number(n));
    }
    double *active = calloc(n + 1, sizeof *active);
    ZxValue *ids = calloc(n + 1, sizeof *ids);
    if (!active || !ids) {
      free(active);
      free(ids);
      return error(r, "memory");
    }
    size_t used = zx_audio_web_active(state->voices, active, n);
    for (size_t i = 0; i < used; i++) {
      zx_audio_web_control(host, &state->voices, "pause", active[i], 0);
    }
    for (PendingVoice *p = state->pending; p; p = p->next) {
      if (!p->paused) {
        p->paused = 1;
        active[used++] = p->id;
      }
    }
    for (size_t i = 0; i < used; i++) {
      ids[i] = zx_number(active[i]);
    }
    ZxValue all = zx_array(r, ids, used);
    free(active);
    free(ids);
    return result(r, "ids", all);
  }
  if (is(op, "queue")) {
    int n = activate(state, host, plan, id, 0, -1);
    return n ? result(r, "queued", zx_number(n)) : error(r, "voice");
  }
  if (is(op, "tell") || is(op, "seek") || is(op, "voiceState")) {
    PendingVoice *p = *pending_link(state, id);
    if (is(op, "tell")) {
      double t = p ? p->offset : zx_audio_web_tell(host, state->voices, id);
      return t >= 0 ? result(r, "frames", zx_number(round(t * AUDIO_RATE)))
                    : error(r, "voice");
    }
    ZxValue looping = field(r, plan, "loop");
    int loop = looping.type == ZX_BOOLEAN ? zx_truth(looping) : -1;
    double seconds = -1, rate = 0;
    if (is(op, "seek")) {
      seconds = fmax(0, number(field(r, plan, "seconds"), 0));
    } else {
      rate = number(
          zx_call(r, host.callback,
                  (ZxValue[]){zx_utf8(r, "configure"), zx_number(id), request}, 3),
          0);
    }
    if (p) {
      if (loop >= 0) {
        p->loop = loop;
      }
      if (seconds >= 0) {
        p->offset = seconds;
      }
      if (rate > 0) {
        p->rate = rate;
      }
    } else if (!(is(op, "seek") ? zx_audio_web_seek(host, &state->voices, id, seconds)
                                : zx_audio_web_adjust(host, &state->voices, id, seconds,
                                                      rate, loop))) {
      return error(r, "voice");
    }
    return zx_object(r, NULL, NULL, 0);
  }
  if (is(op, "unload")) {
    unload(state, host, (uint32_t)id);
    return zx_object(r, NULL, NULL, 0);
  }
  if (is(op, "loadPoll")) {
    WebSound **link = sound_link(state, id), *sound = *link;
    if (sound && sound->state == LOAD_PENDING) {
      return result(r, "pending", zx_boolean(1));
    }
    if (sound && sound->state == LOAD_READY) {
      sound->state = LOAD_CONSUMED;
      return result(r, "sound", zx_number(id));
    }
    if (sound && sound->state == LOAD_FAILED) {
      *link = sound->next;
      free(sound);
    }
    return error(r, "decode");
  }
  if (is(op, "decode")) {
    WebSound *sound = new_sound(state, (uint32_t)id, 0);
    double size = field(r, plan, "size").number;
    if (!sound) {
      return error(r, "decode");
    }
    if (!zx_truth(zx_audio_web_effect(host, "decodeUpload", (double[]){id, size}, 2))) {
      unload(state, host, (uint32_t)id);
      return error(r, "decode");
    }
    return result(r, "ok", zx_boolean(1));
  }
  if (is(op, "stop") || is(op, "stopAll") || is(op, "pause") || is(op, "resume") ||
      is(op, "volume") || is(op, "playing")) {
    return control(state, host, plan, op);
  }
  ZxValue data =
      zx_call(r, host.callback, (ZxValue[]){zx_utf8(r, "mixer"), request}, 2);
  return data.type == ZX_STRING ? zx_json_parse(r, data, 0) : error(r, "unavailable");
}

static ZxValue command(ZxRuntime *r, ZxValue self, const ZxValue *args, size_t count) {
  WebState *state = web_state(self);
  if (state->closed || count != 3 || args[0].type != ZX_FUNCTION) {
    return zx_void();
  }
  WebAudio host = {r, args[0]};
  /* Long reading sessions can exceed the decoded buffer budget even with
     only one voice at a time. Between voices, release the late buffers before
     the next request needs space. The original encoded resources stay valid. */
  if (!state->voices && !state->pending &&
      state->late_bytes >= DECODED_BUDGET * 3 / 4) {
    for (size_t i = state->embedded_count; i < state->resource_count; i++) {
      if (state->resources[i] > 0) {
        zx_audio_web_effect(host, "dropBuffer", &(double){(double)i}, 1);
        state->resources[i] = RESOURCE_COLD;
      }
    }
    state->late_bytes = 0;
  }
  scan_resources(state, host, args[1]);
  ZxValue plan = validate(r, state, args[2]);
  return zx_json_stringify(r, dispatch(state, host, args[2], plan));
}

static ZxValue stage(ZxRuntime *r, ZxValue self, const ZxValue *args, size_t count) {
  WebState *state = web_state(self);
  if (state->closed || count != 2 || args[0].type != ZX_FUNCTION ||
      args[1].type != ZX_OBJECT) {
    return zx_boolean(0);
  }
  double id = resource_index(field(r, args[1], "id"));
  double size = number(field(r, args[1], "size"), 0);
  if (id < AUDIO_LOAD_ID_MIN || size < 1 || size > STREAM_LIMIT ||
      floor(size) != size || size > DECODED_BUDGET - state->stream_bytes ||
      *sound_link(state, id)) {
    return zx_boolean(0);
  }
  WebSound *sound = new_sound(state, (uint32_t)id, (size_t)size);
  if (!sound) {
    return zx_boolean(0);
  }
  state->stream_bytes += sound->encoded;
  WebAudio host = {r, args[0]};
  if (!zx_truth(zx_audio_web_effect(host, "stage", (double[]){id, size}, 2))) {
    unload(state, host, (uint32_t)id);
    return zx_boolean(0);
  }
  return zx_boolean(1);
}

static ZxValue decoded(ZxRuntime *r, ZxValue self, const ZxValue *args, size_t count) {
  (void)r;
  WebState *state = web_state(self);
  if (state->closed || count != 3) {
    return zx_boolean(0);
  }
  double id = resource_index(args[0]);
  double frames = resource_index(args[1]);
  double channels = resource_index(args[2]);
  if (id < 0) {
    return zx_boolean(0);
  }
  if (id >= AUDIO_LOAD_ID_MIN) {
    WebSound *sound = *sound_link(state, id);
    if (!sound || sound->state != LOAD_PENDING || sound->encoded) {
      return zx_boolean(0);
    }
    if (frames < 1 || frames > DECODED_BUDGET / 8 - state->downloaded_frames) {
      sound->state = LOAD_FAILED;
      return zx_boolean(0);
    }
    sound->frames = (uint32_t)frames;
    state->downloaded_frames += sound->frames;
    sound->state = LOAD_READY;
  } else {
    if (id >= state->resource_count ||
        state->resources[(size_t)id] != RESOURCE_DECODING) {
      return zx_boolean(0);
    }
    state->resources[(size_t)id] = 0;
    if (frames < 1 || channels < 1) {
      return zx_boolean(0);
    }
    if (id >= state->embedded_count) {
      double bytes = frames * channels * 4;
      if (bytes > DECODED_BUDGET - state->late_bytes) {
        return zx_boolean(0);
      }
      state->late_bytes += (size_t)bytes;
    }
    state->resources[(size_t)id] = (int64_t)frames;
  }
  return zx_boolean(1);
}

static ZxValue notify(ZxRuntime *r, ZxValue self, const ZxValue *args, size_t count) {
  WebState *state = web_state(self);
  if (state->closed || count < 2 || args[0].type != ZX_FUNCTION) {
    return zx_void();
  }
  WebAudio host = {r, args[0]};
  if (is(args[1], "flush")) {
    flush(state, host);
  } else if (is(args[1], "dispose")) {
    dispose_state(state);
  } else if (count == 4 && is(args[1], "stream")) {
    double id = resource_index(args[2]);
    WebSound *sound = *sound_link(state, id);
    if (!sound || sound->state != LOAD_PENDING || !sound->encoded) {
      return zx_boolean(0);
    }
    double frames = floor(number(args[3], 0) * AUDIO_RATE);
    if (frames < 1 || frames > UINT32_MAX) {
      state->stream_bytes -= sound->encoded;
      sound->encoded = 0;
      sound->state = LOAD_FAILED;
      stream_drop(stream_find(state, id));
      return zx_boolean(0);
    }
    sound->frames = (uint32_t)frames;
    sound->state = LOAD_READY;
    return zx_boolean(1);
  } else if (count == 5 && is(args[1], "ended")) {
    zx_audio_web_ended(host, &state->voices, number(args[2], 0), number(args[3], -1),
                       zx_truth(args[4]));
  }
  return zx_void();
}

/* The browser copies each octet as a code unit without creating ZX numbers. */
static ZxValue read_upload(ZxRuntime *runtime, ZxValue self, const ZxValue *args,
                           size_t count) {
  if (count != 2) {
    return zx_void();
  }
  WebState *state = web_state(self);
  double id = number(args[0], -1);
  double offset = number(args[1], -1);
  StreamUpload *stream = stream_find(state, id);
  if (stream) {
    unsigned char bytes[AUDIO_UPLOAD_CHUNK];
    size_t length;
    if (offset != stream->offset ||
        !files_reader_read(stream->reader, stream->offset, bytes, sizeof bytes, &length,
                           NULL, 0) ||
        !length || length > stream->size - stream->offset) {
      stream_drop(stream);
      return zx_void();
    }
    uint16_t units[AUDIO_UPLOAD_CHUNK];
    for (size_t i = 0; i < length; i++) {
      units[i] = bytes[i];
    }
    stream->offset += length;
    if (stream->offset == stream->size) {
      stream_drop(stream);
    }
    return zx_string(runtime, units, length);
  }
  AudioUpload *upload = audio_upload_find(&state->uploads, id);
  if (!upload || !upload->finished || !(offset >= 0 && offset < upload->size) ||
      floor(offset) != offset) {
    return zx_void();
  }
  size_t start = (size_t)offset, length = upload->size - start;
  if (length > AUDIO_UPLOAD_CHUNK) {
    length = AUDIO_UPLOAD_CHUNK;
  }
  uint16_t units[AUDIO_UPLOAD_CHUNK];
  for (size_t i = 0; i < length; i++) {
    units[i] = upload->bytes[start + i];
  }
  if (start + length == upload->size) {
    audio_upload_drop(upload);
  }
  return zx_string(runtime, units, length);
}

static ZxValue load_stream(ZxRuntime *r, ZxValue self, const ZxValue *args,
                           size_t count) {
  WebState *state = web_state(self);
  ZxValue id = zx_void();
  StreamUpload *stream = stream_find(state, 0);
  if (count == 2 && stream && state->uploads.next != UINT32_MAX) {
    FilesReader *reader = files_reader_from_value(args[1]);
    size_t size;
    if (files_reader_size(reader, &size, NULL, 0) && size) {
      FilesReader *copy = files_reader_clone(reader, NULL, 0);
      if (copy) {
        *stream =
            (StreamUpload){.reader = copy, .size = size, .id = ++state->uploads.next};
        ZxValue keys[] = {zx_utf8(r, "id"), zx_utf8(r, "size")};
        ZxValue values[] = {zx_number(stream->id), zx_number((double)size)};
        ZxValue request = zx_object(r, keys, values, 2);
        ZxValue provider = zx_value_service(r, zx_utf8(r, "audio"));
        ZxValue accepted = zx_call(r, provider, &request, 1);
        if (accepted.type == ZX_BOOLEAN && accepted.number) {
          id = values[0];
        } else {
          stream_drop(stream);
        }
      }
    }
  }
  return zx_audio_load_handle(r, count ? args[0] : zx_void(), id, zx_void());
}

void zx_audio_web_register(ZxRuntime *runtime) {
  WebState *web = calloc(1, sizeof *web);
  if (!web) {
    zx_error("cannot allocate audio uploads");
  }
  web->uploads.next = AUDIO_LOAD_ID_MIN - 1;
  ZxValue state = zx_userdata(runtime, &uploads_class, web, zx_void());
  zx_register_native_with_captures(runtime, "audio.loadStream", load_stream, &state, 1);
  zx_register_native_with_captures(runtime, "audio.webWarm", warm, &state, 1);
  zx_register_native_with_captures(runtime, "audio.webCommand", command, &state, 1);
  zx_register_native_with_captures(runtime, "audio.webStage", stage, &state, 1);
  zx_register_native_with_captures(runtime, "audio.webDecoded", decoded, &state, 1);
  zx_register_native_with_captures(runtime, "audio.webNotify", notify, &state, 1);
  zx_register_native_with_captures(runtime, "audio.webReadUpload", read_upload, &state,
                                   1);
}
