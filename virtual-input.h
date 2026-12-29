#ifndef ZIRAN_AUDIO_VIRTUAL_INPUT_H
#define ZIRAN_AUDIO_VIRTUAL_INPUT_H
#include <sndfile.h>
#include <limits.h>

typedef struct VirtualInput {
  struct VirtualInput *next;
  SNDFILE *file;
  double id;
  ZxRuntime *runtime;
  ZxValue callback;
} VirtualInput;

static ZxValue vio_call(VirtualInput *s, int op, sf_count_t n, int origin) {
  ZxValue args[] = {zx_number(op), zx_number((uint32_t)n),
                    zx_number((int32_t)(n >> 32)), zx_number(origin)};
  return zx_call(s->runtime, s->callback, args, 4);
}

static int vio_integer(ZxValue v, double min, double max) {
  return v.type == ZX_NUMBER && v.number >= min && v.number <= max &&
         trunc(v.number) == v.number;
}

static sf_count_t vio_count(ZxValue a) {
  if (a.type != ZX_ARRAY || a.heap->length != 2 ||
      !vio_integer(a.heap->items[0], 0, UINT32_MAX) ||
      !vio_integer(a.heap->items[1], INT32_MIN, INT32_MAX)) {
    return -1;
  }
  return (sf_count_t)a.heap->items[1].number * 4294967296LL +
         (uint32_t)a.heap->items[0].number;
}

static sf_count_t vio_length(void *s) {
  return vio_count(vio_call(s, 0, 0, 0));
}

static sf_count_t vio_seek(sf_count_t n, int origin, void *s) {
  return vio_count(vio_call(s, 1, n, origin));
}

static sf_count_t vio_tell(void *s) {
  return vio_count(vio_call(s, 2, 0, 0));
}

static sf_count_t vio_read(void *dst, sf_count_t n, void *s) {
  ZxValue bytes = vio_call(s, 3, n, 0);
  if (bytes.type != ZX_STRING || n < 0 || bytes.heap->length > (uint64_t)n) {
    return 0;
  }
  for (size_t i = 0; i < bytes.heap->length; i++) {
    if (bytes.heap->text[i] > 255) {
      return 0;
    }
    ((unsigned char *)dst)[i] = bytes.heap->text[i];
  }
  return (sf_count_t)bytes.heap->length;
}

static ZxValue vio_open(ZxRuntime *r, VirtualInput **head, double *next,
                        ZxValue *args) {
  if (args[1].type != ZX_FUNCTION || !vio_integer(args[2], INT_MIN, INT_MAX) ||
      !vio_integer(args[3], INT_MIN, INT_MAX) ||
      !vio_integer(args[4], INT_MIN, INT_MAX)) {
    return zx_void();
  }
  VirtualInput *s = calloc(1, sizeof *s);
  if (!s) {
    return zx_void();
  }
  s->runtime = r;
  s->callback = args[1];
  SF_VIRTUAL_IO io = {vio_length, vio_seek, vio_read, NULL, vio_tell};
  SF_INFO info = {.format = (int)args[2].number,
                  .samplerate = (int)args[3].number,
                  .channels = (int)args[4].number};
  s->file = sf_open_virtual(&io, SFM_READ, &info, s);
  s->callback = zx_void();
  if (!s->file) {
    free(s);
    return zx_void();
  }
  s->next = *head;
  *head = s;
  s->id = ++*next;
  ZxValue values[] = {zx_number(s->id),
                      zx_number((uint32_t)info.frames),
                      zx_number((int32_t)(info.frames >> 32)),
                      zx_number(info.samplerate),
                      zx_number(info.channels),
                      zx_number(info.format),
                      zx_number(info.sections),
                      zx_number(info.seekable)};
  return zx_array(r, values, 8);
}

static int vio_close(VirtualInput **link) {
  VirtualInput *s = *link;
  *link = s->next;
  int result = sf_close(s->file);
  free(s);
  return result;
}
#endif
