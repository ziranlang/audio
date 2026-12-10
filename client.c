#include "zx/json.h"

#ifdef __EMSCRIPTEN__
void zx_audio_web_register(ZxRuntime *runtime);
#endif

static ZxValue field(ZxRuntime *r, ZxValue object, const char *key) {
  return zx_get(r, object, zx_utf8(r, key));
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
  return count == 3 ? start(r, args[0], "play", "sound",
                            field(r, args[1], "__ziranResource"), args[2])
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
  ZxValue values[] = {field(r, sound, "__ziranResource"),
                      number_default(field(r, part, "start"), 0),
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
  ZxValue values[] = {zx_utf8(r, "duration"), field(r, args[1], "__ziranResource")};
  return result_number(r, call(r, args[0], keys, values, 2), "seconds");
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
#ifdef __EMSCRIPTEN__
  zx_audio_web_register(r);
#endif
}
