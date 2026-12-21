#include "../wire.h"
#include <assert.h>
#include <stdio.h>

void zx_audio_register(ZxRuntime *, void *);
static unsigned calls;
static const char *reply = "{\"id\":17}";

static ZxValue transport(ZxRuntime *r, ZxValue self, const ZxValue *args,
                         size_t count) {
  (void)self;
  calls++;
  assert(count == 1);
  ZiranJsonHostResult request = ziran_json_host_read(r, args[0]);
  assert(!request.error && request.value.type == ZX_OBJECT);
  assert(zx_get(r, request.value, zx_utf8(r, "sound")).number == 77);
  assert(zx_get(r, request.value, zx_utf8(r, "volume")).number == 1);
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
  zx_dispose(&r);
  puts("Audio protocol: request defaults, malformed/error replies and invalid sound "
       "passed");
  return 0;
}
