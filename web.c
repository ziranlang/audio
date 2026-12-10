#include "protocol.h"
#include "zx/json.h"
#include "upload.h"

#include <math.h>
#include <stdint.h>
#include <string.h>

static void dispose_uploads(void *data) {
  audio_upload_dispose(data);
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

static size_t sound_frames(ZxValue lengths, double index) {
  if (!(index >= 0 && index < lengths.heap->length && floor(index) == index)) {
    return 0;
  }
  double length = number(lengths.heap->items[(size_t)index], 0);
  return length > 0 && length <= UINT32_MAX ? (size_t)length : 0;
}

/* These are the browser sink's sample ranges, already checked in the same
 * 48 kHz frame units used by the native playback engine. */
static ZxValue clip(ZxRuntime *runtime, double sound, size_t first, size_t frames) {
  ZxValue keys[] = {zx_utf8(runtime, "sound"), zx_utf8(runtime, "first"),
                    zx_utf8(runtime, "frames")};
  ZxValue values[] = {zx_number(sound), zx_number(first), zx_number(frames)};
  return zx_object(runtime, keys, values, 3);
}

static ZxValue play(ZxRuntime *runtime, ZxValue request, ZxValue lengths,
                    int sequence) {
  ZxValue clips[AUDIO_MAX_PARTS];
  size_t used = 0;
  if (!sequence) {
    double sound = number(field(runtime, request, "sound"), -1);
    size_t frames = sound_frames(lengths, sound);
    if (!frames) {
      return error(runtime, "sound");
    }
    clips[used++] = clip(runtime, sound, 0, frames);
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
        frames = sound_frames(lengths, sound);
        if (!frames) {
          return error(runtime, "sound");
        }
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
  if (count != 2 || args[0].type != ZX_STRING || args[0].heap->length > 65536 ||
      args[1].type != ZX_ARRAY) {
    return error(runtime, "request");
  }
  ZxValue request = field(runtime, zx_json_parse(runtime, args[0], 1), "value");
  ZxValue operation = field(runtime, request, "op");
  AudioUploads *uploads = zx_userdata_data(self.heap->items[0], &uploads_class);
  if (is(operation, "loadBegin")) {
    if (!uploads->next) {
      uploads->next = (uint32_t)args[1].heap->length;
    }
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
    ZxValue *bytes = malloc(upload->size * sizeof *bytes);
    if (!bytes) {
      audio_upload_drop(upload);
      return error(runtime, "memory");
    }
    for (size_t i = 0; i < upload->size; i++) {
      bytes[i] = zx_number(upload->bytes[i]);
    }
    ZxValue keys[] = {zx_utf8(runtime, "op"), zx_utf8(runtime, "id"),
                      zx_utf8(runtime, "bytes")};
    ZxValue values[] = {zx_utf8(runtime, "decode"), zx_number(upload->id),
                        zx_array(runtime, bytes, upload->size)};
    free(bytes);
    audio_upload_drop(upload);
    return zx_object(runtime, keys, values, 3);
  }
  if (is(operation, "loadPoll") || is(operation, "unload")) {
    double id = number(field(runtime, request, "id"), 0);
    if (!(id > 0 && id <= uploads->next && floor(id) == id)) {
      return error(runtime, "load");
    }
    if (is(operation, "unload")) {
      audio_upload_drop(audio_upload_find(uploads, id));
    }
    ZxValue keys[] = {zx_utf8(runtime, "op"), zx_utf8(runtime, "id")};
    ZxValue values[] = {operation, zx_number(id)};
    return zx_object(runtime, keys, values, 2);
  }
  if (is(operation, "play") || is(operation, "sequence")) {
    return play(runtime, request, args[1], is(operation, "sequence"));
  }
  if (is(operation, "duration")) {
    size_t frames = sound_frames(args[1], number(field(runtime, request, "sound"), -1));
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

void zx_audio_web_register(ZxRuntime *runtime) {
  AudioUploads *uploads = calloc(1, sizeof *uploads);
  if (!uploads) {
    zx_error("cannot allocate audio uploads");
  }
  ZxValue state = zx_userdata(runtime, &uploads_class, uploads, zx_void());
  zx_register_native_with_captures(runtime, "audio.webCommand", command, &state, 1);
}
