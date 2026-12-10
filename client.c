#include "zx/json.h"
#include "upload.h"

#ifdef __EMSCRIPTEN__
void zx_audio_web_register(ZxRuntime *runtime);
#endif

static ZxValue field(ZxRuntime *r, ZxValue object, const char *key) {
  return object.type == ZX_OBJECT || object.type == ZX_TABLE
             ? zx_get(r, object, zx_utf8(r, key))
             : zx_void();
}

static ZxValue number_default(ZxValue value, double fallback) {
  return value.type == ZX_VOID ? zx_number(fallback) : value;
}

static int is_true(ZxValue value) {
  return value.type == ZX_BOOLEAN && value.number != 0;
}

static ZxValue call(ZxRuntime *r, ZxValue transport, const ZxValue *keys,
                    const ZxValue *values, size_t count) {
  ZxValue wire = zx_json_stringify(r, zx_object(r, keys, values, count));
  ZxValue reply = zx_call(r, transport, &wire, 1);
  if (reply.type != ZX_STRING) {
    return zx_void();
  }
  ZxValue result = field(r, zx_json_parse(r, reply, 1), "value");
  if ((result.type == ZX_OBJECT || result.type == ZX_ARRAY) &&
      field(r, result, "error").type == ZX_VOID) {
    return result;
  }
  return zx_void();
}

static ZxValue result_number(ZxRuntime *r, ZxValue result, const char *key) {
  ZxValue value = result.type == ZX_OBJECT ? field(r, result, key) : zx_void();
  return value.type == ZX_NUMBER ? value : zx_number(0);
}

static ZxValue sound_index(ZxRuntime *r, ZxValue sound) {
  ZxValue loaded = field(r, sound, "__ziranAudioSound");
  return loaded.type == ZX_NUMBER ? loaded : field(r, sound, "__ziranResource");
}

static ZxValue start(ZxRuntime *r, ZxValue transport, const char *operation,
                     const char *input_name, ZxValue input, ZxValue options) {
  ZxValue keys[] = {zx_utf8(r, "op"), zx_utf8(r, input_name), zx_utf8(r, "volume"),
                    zx_utf8(r, "loop")};
  ZxValue volume = field(r, options, "volume");
  ZxValue loop = field(r, options, "loop");
  ZxValue values[] = {zx_utf8(r, operation), input, number_default(volume, 1),
                      zx_boolean(is_true(loop))};
  return result_number(r, call(r, transport, keys, values, 4), "id");
}

static ZxValue play(ZxRuntime *r, ZxValue self, const ZxValue *args, size_t count) {
  (void)self;
  return count == 3
             ? start(r, args[0], "play", "sound", sound_index(r, args[1]), args[2])
             : zx_number(0);
}

static ZxValue make_part(ZxRuntime *r, ZxValue part) {
  ZxValue sound = field(r, part, "sound");
  if (sound.type == ZX_VOID) {
    ZxValue key = zx_utf8(r, "silence");
    ZxValue value = number_default(field(r, part, "silence"), 0);
    return zx_object(r, &key, &value, 1);
  }
  ZxValue keys[] = {zx_utf8(r, "sound"), zx_utf8(r, "start"), zx_utf8(r, "duration")};
  ZxValue values[] = {sound_index(r, sound), number_default(field(r, part, "start"), 0),
                      number_default(field(r, part, "duration"), -1)};
  return zx_object(r, keys, values, 3);
}

static ZxValue play_sequence(ZxRuntime *r, ZxValue self, const ZxValue *args,
                             size_t count) {
  (void)self;
  if (count != 3) {
    return zx_number(0);
  }
  ZxValue parts = args[1];
  if (parts.type != ZX_ARRAY) {
    zx_error("array method requires an array");
  }
  ZxValue request = zx_array(r, NULL, 0);
  for (size_t i = 0; i < parts.heap->length; i++) {
    zx_set(r, request, zx_number((double)i), make_part(r, parts.heap->items[i]));
  }
  return start(r, args[0], "sequence", "parts", request, args[2]);
}

static ZxValue voice(ZxRuntime *r, ZxValue operation, const ZxValue *args,
                     size_t count) {
  if (count != 2) {
    return zx_void();
  }
  ZxValue keys[] = {zx_utf8(r, "op"), zx_utf8(r, "id")};
  ZxValue values[] = {operation, args[1]};
  return call(r, args[0], keys, values, 2);
}

static ZxValue control(ZxRuntime *r, ZxValue self, const ZxValue *args, size_t count) {
  voice(r, self.heap->items[0], args, count);
  return zx_void();
}

static ZxValue stop_all(ZxRuntime *r, ZxValue self, const ZxValue *args, size_t count) {
  (void)self;
  if (count == 1) {
    ZxValue key = zx_utf8(r, "op"), value = zx_utf8(r, "stopAll");
    call(r, args[0], &key, &value, 1);
  }
  return zx_void();
}

static ZxValue is_playing(ZxRuntime *r, ZxValue self, const ZxValue *args,
                          size_t count) {
  (void)self;
  ZxValue result = voice(r, zx_utf8(r, "playing"), args, count);
  return zx_boolean(result.type == ZX_OBJECT && is_true(field(r, result, "playing")));
}

static ZxValue set_volume(ZxRuntime *r, ZxValue self, const ZxValue *args,
                          size_t count) {
  (void)self;
  if (count == 3) {
    ZxValue keys[] = {zx_utf8(r, "op"), zx_utf8(r, "id"), zx_utf8(r, "volume")};
    ZxValue values[] = {zx_utf8(r, "volume"), args[1], args[2]};
    call(r, args[0], keys, values, 3);
  }
  return zx_void();
}

static ZxValue duration(ZxRuntime *r, ZxValue self, const ZxValue *args, size_t count) {
  (void)self;
  if (count != 2) {
    return zx_number(0);
  }
  ZxValue keys[] = {zx_utf8(r, "op"), zx_utf8(r, "sound")};
  ZxValue values[] = {zx_utf8(r, "duration"), sound_index(r, args[1])};
  return result_number(r, call(r, args[0], keys, values, 2), "seconds");
}

static ZxValue load_state(ZxRuntime *r, const char *state) {
  ZxValue key = zx_utf8(r, "state"), value = zx_utf8(r, state);
  return zx_object(r, &key, &value, 1);
}

static ZxValue load_call(ZxRuntime *r, ZxValue state, const char *op) {
  ZxValue keys[] = {zx_utf8(r, "op"), zx_utf8(r, "id")};
  ZxValue values[] = {zx_utf8(r, op), field(r, state, "id")};
  return call(r, field(r, state, "host"), keys, values, 2);
}

static ZxValue load_poll(ZxRuntime *r, ZxValue self, const ZxValue *args,
                         size_t count) {
  (void)args;
  (void)count;
  ZxValue state = self.heap->items[0];
  ZxValue final = field(r, state, "final");
  if (final.type != ZX_VOID) {
    return final;
  }
  ZxValue result = load_call(r, state, "loadPoll");
  ZxValue index = field(r, result, "sound");
  if (index.type == ZX_NUMBER) {
    ZxValue key = zx_utf8(r, "__ziranAudioSound");
    ZxValue keys[] = {zx_utf8(r, "state"), zx_utf8(r, "sound")};
    ZxValue values[] = {zx_utf8(r, "ready"), zx_object(r, &key, &index, 1)};
    final = zx_object(r, keys, values, 2);
  } else if (is_true(field(r, result, "pending"))) {
    return load_state(r, "pending");
  } else {
    final = load_state(r, "failed");
  }
  zx_set(r, state, zx_utf8(r, "final"), final);
  return final;
}

static ZxValue load_cancel(ZxRuntime *r, ZxValue self, const ZxValue *args,
                           size_t count) {
  (void)args;
  (void)count;
  ZxValue state = self.heap->items[0];
  load_call(r, state, "unload");
  zx_set(r, state, zx_utf8(r, "final"), load_state(r, "failed"));
  return zx_void();
}

static ZxValue load_sound(ZxRuntime *r, ZxValue self, const ZxValue *args,
                          size_t count) {
  (void)self;
  ZxValue keys[] = {zx_utf8(r, "host"), zx_utf8(r, "id"), zx_utf8(r, "final")};
  ZxValue values[] = {count > 0 ? args[0] : zx_void(), zx_number(0), zx_void()};
  ZxValue state = zx_object(r, keys, values, 3);
  ZxRoots roots = {r->roots, &state, 1};
  r->roots = &roots;
  int valid = count == 2 && args[1].type == ZX_ARRAY && args[1].heap->length > 0 &&
              args[1].heap->length <= AUDIO_UPLOAD_BYTES;
  for (size_t i = 0; valid && i < args[1].heap->length; i++) {
    ZxValue byte = args[1].heap->items[i];
    valid = byte.type == ZX_NUMBER && byte.number >= 0 && byte.number <= 255 &&
            floor(byte.number) == byte.number;
  }
  if (valid) {
    ZxValue names[] = {zx_utf8(r, "op"), zx_utf8(r, "size")};
    ZxValue data[] = {zx_utf8(r, "loadBegin"), zx_number((double)args[1].heap->length)};
    ZxValue id = field(r, call(r, args[0], names, data, 2), "id");
    valid = id.type == ZX_NUMBER && id.number > 0;
    if (valid) {
      zx_set(r, state, zx_utf8(r, "id"), id);
      for (size_t offset = 0; valid && offset < args[1].heap->length;) {
        size_t length = args[1].heap->length - offset;
        if (length > AUDIO_UPLOAD_CHUNK) {
          length = AUDIO_UPLOAD_CHUNK;
        }
        ZxValue chunk_keys[] = {zx_utf8(r, "op"), zx_utf8(r, "id"),
                                zx_utf8(r, "offset"), zx_utf8(r, "bytes")};
        ZxValue chunk_values[] = {zx_utf8(r, "loadChunk"), id,
                                  zx_number((double)offset),
                                  zx_array(r, args[1].heap->items + offset, length)};
        valid = is_true(field(r, call(r, args[0], chunk_keys, chunk_values, 4), "ok"));
        offset += length;
      }
      if (valid) {
        valid = is_true(field(r, load_call(r, state, "loadFinish"), "ok"));
      }
      if (!valid) {
        load_call(r, state, "unload");
      }
    }
  }
  if (!valid) {
    zx_set(r, state, zx_utf8(r, "final"), load_state(r, "failed"));
  }
  ZxValue method_keys[] = {zx_utf8(r, "poll"), zx_utf8(r, "cancel")};
  ZxValue methods[] = {zx_native_closure(r, load_poll, &state, 1),
                       zx_native_closure(r, load_cancel, &state, 1)};
  ZxValue result = zx_object(r, method_keys, methods, 2);
  r->roots = roots.parent;
  return result;
}

static ZxValue release_sound(ZxRuntime *r, ZxValue self, const ZxValue *args,
                             size_t count) {
  (void)self;
  if (count == 2) {
    ZxValue keys[] = {zx_utf8(r, "op"), zx_utf8(r, "id")};
    ZxValue values[] = {zx_utf8(r, "unload"), field(r, args[1], "__ziranAudioSound")};
    call(r, args[0], keys, values, 2);
  }
  return zx_void();
}

void zx_audio_register(ZxRuntime *r, void *platform) {
  (void)platform;
  zx_register_native(r, "audio.play", play);
  zx_register_native(r, "audio.playSequence", play_sequence);
  const char *actions[] = {"stop", "pause", "resume"};
  const char *bindings[] = {"audio.stop", "audio.pause", "audio.resume"};
  for (size_t i = 0; i < sizeof actions / sizeof actions[0]; i++) {
    ZxValue op = zx_utf8(r, actions[i]);
    zx_register_native_with_captures(r, bindings[i], control, &op, 1);
  }
  zx_register_native(r, "audio.stopAll", stop_all);
  zx_register_native(r, "audio.isPlaying", is_playing);
  zx_register_native(r, "audio.setVolume", set_volume);
  zx_register_native(r, "audio.duration", duration);
  zx_register_native(r, "audio.load", load_sound);
  zx_register_native(r, "audio.release", release_sound);
#ifdef __EMSCRIPTEN__
  zx_audio_web_register(r);
#endif
}
