#include "../wire.h"
#include <assert.h>
#include <stdio.h>

void zx_audio_register(ZxRuntime *, void *);
static unsigned calls;
static const char *reply = "{\"id\":17}";
static double volume = 1;
static int loop;

static ZxValue transport(ZxRuntime *r, ZxValue self, const ZxValue *args,
                         size_t count) {
  (void)self;
  calls++;
  assert(count == 1);
  ZiranJsonHostResult request = ziran_json_host_read(r, args[0]);
  assert(!request.error && request.value.type == ZX_OBJECT);
  assert(zx_get(r, request.value, zx_utf8(r, "sound")).number == 77);
  assert(zx_get(r, request.value, zx_utf8(r, "volume")).number == volume);
  ZxValue repeat = zx_get(r, request.value, zx_utf8(r, "loop"));
  assert(repeat.type == ZX_BOOLEAN && repeat.number == loop);
  return zx_utf8(r, reply);
}

int main(void) {
  ZxRuntime r = {0};
  zx_audio_register(&r, NULL);
  ZxValue key = zx_utf8(&r, "__ziranAudioSound"), id = zx_number(77);
  ZxValue args[] = {zx_native_closure(&r, transport, NULL, 0),
                    zx_object(&r, &key, &id, 1), zx_object(&r, NULL, NULL, 0)};
  ZxValue play = zx_native(&r, zx_utf8(&r, "audio.play"));
  assert(zx_call(&r, play, args, 3).number == 17 && calls == 1);
  reply = "{";
  assert(zx_call(&r, play, args, 3).number == 0 && calls == 2);
  reply = "{\"error\":\"sound\"}";
  assert(zx_call(&r, play, args, 3).number == 0 && calls == 3);
  args[1] = zx_void();
  assert(zx_call(&r, play, args, 3).number == 0 && calls == 3);
  args[1] = zx_array(&r, &id, 1);
  assert(zx_call(&r, play, args, 3).number == 0 && calls == 3);
  key = zx_utf8(&r, "__ziranResource");
  args[1] = zx_object(&r, &key, &id, 1);
  reply = "{\"id\":23}";
  ZxValue keys[] = {zx_utf8(&r, "volume"), zx_utf8(&r, "loop")};
  volume = 0.25;
  loop = 1;
  ZxValue values[] = {zx_number(volume), zx_boolean(loop)};
  args[2] = zx_object(&r, keys, values, 2);
  assert(zx_call(&r, play, args, 3).number == 23 && calls == 4);
  zx_dispose(&r);
  puts("Audio protocol passed for sound and resource records, playback options, "
       "invalid handles and reply errors");
  return 0;
}
