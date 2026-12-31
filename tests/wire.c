#include "../wire.h"
#include "../upload.h"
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

/* Cross a poll boundary with every byte value, including JSON escapes, and
 * finish with a short chunk. Mutating the source must not affect the upload. */
enum { SIZE = 4 * AUDIO_UPLOAD_CHUNK + 17 };

static unsigned char received[SIZE];
static AudioUpload upload = {.bytes = received, .size = SIZE};

static ZxValue receive(ZxRuntime *r, ZxValue self, const ZxValue *args, size_t count) {
  (void)self;
  assert(count == 1);
  ZxValue request = audio_read_reply(r, args[0]);
  ZxValue op = zx_get(r, request, zx_utf8(r, "op"));
  if (zx_same_value(op, zx_utf8(r, "loadBegin"))) {
    assert(zx_get(r, request, zx_utf8(r, "size")).number == SIZE);
    return zx_utf8(r, "{\"id\":2147483648}");
  }
  assert(zx_get(r, request, zx_utf8(r, "id")).number == AUDIO_LOAD_ID_MIN);
  if (zx_same_value(op, zx_utf8(r, "loadChunk"))) {
    ZxValue bytes = zx_get(r, request, zx_utf8(r, "bytes"));
    assert(bytes.type == ZX_STRING);
    double offset = zx_get(r, request, zx_utf8(r, "offset")).number;
    assert(audio_upload_chunk(r, &upload, offset, bytes));
  } else if (zx_same_value(op, zx_utf8(r, "loadFinish"))) {
    assert(upload.used == SIZE);
    upload.finished = 1;
  } else {
    assert(zx_same_value(op, zx_utf8(r, "loadPoll")) && upload.finished);
    return zx_utf8(r, "{\"sound\":2147483648}");
  }
  return zx_utf8(r, "{\"ok\":true}");
}

static void check_upload(ZxRuntime *r) {
  ZxValue *source = malloc(SIZE * sizeof *source);
  assert(source);
  for (size_t i = 0; i < SIZE; i++) {
    source[i] = zx_number(i & 255);
  }
  ZxValue args[] = {zx_native_closure(r, receive, NULL, 0), zx_array(r, source, SIZE)};
  free(source);
  ZxValue load = zx_native(r, zx_utf8(r, "audio.load"));
  ZxValue handle = zx_call(r, load, args, 2);
  args[1].heap->items[0] = zx_number(123);
  ZxValue poll = zx_get(r, handle, zx_utf8(r, "poll"));
  ZxValue result = zx_call(r, poll, NULL, 0);
  assert(zx_same_value(zx_get(r, result, zx_utf8(r, "state")), zx_utf8(r, "pending")));
  assert(upload.used == 4 * AUDIO_UPLOAD_CHUNK && !upload.finished);
  result = zx_call(r, poll, NULL, 0);
  assert(zx_same_value(zx_get(r, result, zx_utf8(r, "state")), zx_utf8(r, "ready")));
  for (size_t i = 0; i < SIZE; i++) {
    assert(received[i] == (i & 255));
  }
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
  check_upload(&r);
  zx_dispose(&r);
  puts("Audio protocol passed for sound and resource records, playback options, "
       "invalid handles, reply errors and binary uploads");
  return 0;
}
