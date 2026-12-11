#include "protocol.h"
#include "zx/json.h"
#include "upload.h"
#include "reader-native.h"
#include "workspace.h"

#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

typedef struct {
  FilesReader *reader;
  size_t size, offset;
  uint32_t id;
} StreamUpload;

typedef struct {
  AudioUploads uploads;
  StreamUpload streams[AUDIO_UPLOAD_SLOTS];
} WebState;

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

static void dispose_uploads(void *data) {
  WebState *state = data;
  for (size_t i = 0; i < AUDIO_UPLOAD_SLOTS; i++) {
    stream_drop(&state->streams[i]);
  }
  audio_upload_dispose(&state->uploads);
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

static int64_t sound_frames(ZxRuntime *runtime, ZxValue lengths, ZxValue uploads,
                            double index) {
  if (!(index >= 0 && index <= UINT32_MAX && floor(index) == index)) {
    return 0;
  }
  ZxValue value = zx_void();
  if (index >= AUDIO_LOAD_ID_MIN) {
    char key[16];
    snprintf(key, sizeof key, "%u", (unsigned)index);
    value = field(runtime, uploads, key);
  } else if (index < lengths.heap->length) {
    value = lengths.heap->items[(size_t)index];
  }
  double length = number(value, 0);
  return length >= -1 && length <= UINT32_MAX ? (int64_t)length : 0;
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

static ZxValue play(ZxRuntime *runtime, ZxValue request, ZxValue lengths,
                    ZxValue uploads, int sequence) {
  ZxValue clips[AUDIO_MAX_PARTS];
  ZxValue waiting[AUDIO_MAX_PARTS];
  size_t used = 0, waiting_count = 0;
  if (!sequence) {
    double sound = number(field(runtime, request, "sound"), -1);
    int64_t frames = sound_frames(runtime, lengths, uploads, sound);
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
        int64_t available = sound_frames(runtime, lengths, uploads, sound);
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

static ZxValue command(ZxRuntime *runtime, ZxValue self, const ZxValue *args,
                       size_t count) {
  if (count != 3 || args[0].type != ZX_STRING || args[0].heap->length > 65536 ||
      args[1].type != ZX_ARRAY || args[2].type != ZX_OBJECT) {
    return error(runtime, "request");
  }
  ZxValue request = field(runtime, zx_json_parse(runtime, args[0], 1), "value");
  ZxValue operation = field(runtime, request, "op");
  WebState *state = zx_userdata_data(self.heap->items[0], &uploads_class);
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
  if (is(operation, "play") || is(operation, "sequence")) {
    return play(runtime, request, args[1], args[2], is(operation, "sequence"));
  }
  if (is(operation, "duration")) {
    ZxValue sound = field(runtime, request, "sound");
    int64_t frames = sound_frames(runtime, args[1], args[2], number(sound, -1));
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

/* The browser copies each octet as a code unit without creating ZX numbers. */
static ZxValue read_upload(ZxRuntime *runtime, ZxValue self, const ZxValue *args,
                           size_t count) {
  if (count != 2) {
    return zx_void();
  }
  WebState *state = zx_userdata_data(self.heap->items[0], &uploads_class);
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
  WebState *state = zx_userdata_data(self.heap->items[0], &uploads_class);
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
  zx_register_native_with_captures(runtime, "audio.webCommand", command, &state, 1);
  zx_register_native_with_captures(runtime, "audio.webReadUpload", read_upload, &state,
                                   1);
}
