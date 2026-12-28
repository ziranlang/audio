#ifndef ZIRAN_AUDIO_UPLOAD_H
#define ZIRAN_AUDIO_UPLOAD_H

#include "zx/runtime.h"
#include <math.h>
#include <stdint.h>
#include <stdlib.h>

/* Runtime resources can be appended after the service starts. */
#define AUDIO_LOAD_ID_MIN UINT32_C(2147483648)

ZxValue zx_audio_load_handle(ZxRuntime *r, ZxValue host, ZxValue id, ZxValue input);

enum {
  AUDIO_UPLOAD_BYTES = 16 * 1024 * 1024,
  AUDIO_UPLOAD_SLOTS = 4,
  AUDIO_UPLOAD_CHUNK = 8192
};

typedef struct {
  uint32_t id;
  unsigned char *bytes;
  size_t size, used;
  int finished;
} AudioUpload;

typedef struct {
  uint32_t next;
  AudioUpload slots[AUDIO_UPLOAD_SLOTS];
} AudioUploads;

static inline AudioUpload *audio_upload_find(AudioUploads *uploads, double id) {
  for (int i = 0; i < AUDIO_UPLOAD_SLOTS; i++) {
    if (uploads->slots[i].id && uploads->slots[i].id == id) {
      return &uploads->slots[i];
    }
  }
  return NULL;
}

static inline void audio_upload_drop(AudioUpload *upload) {
  if (upload) {
    free(upload->bytes);
    *upload = (AudioUpload){0};
  }
}

static inline AudioUpload *audio_upload_begin(AudioUploads *uploads, double size) {
  if (!(size > 0 && size <= AUDIO_UPLOAD_BYTES && floor(size) == size) ||
      uploads->next == UINT32_MAX) {
    return NULL;
  }
  for (int i = 0; i < AUDIO_UPLOAD_SLOTS; i++) {
    AudioUpload *upload = &uploads->slots[i];
    if (!upload->id) {
      unsigned char *bytes = malloc((size_t)size);
      if (!bytes) {
        return NULL;
      }
      *upload =
          (AudioUpload){.id = ++uploads->next, .bytes = bytes, .size = (size_t)size};
      return upload;
    }
  }
  return NULL;
}

/* A chunk is an array of byte values, or text with one byte in each unit, which
 * programs can fill in one step. Validate all of it before accepting any. */
static inline int audio_upload_chunk(ZxRuntime *r, AudioUpload *upload, double offset,
                                     ZxValue bytes) {
  if (bytes.type == ZX_STRING) {
    bytes = zx_text(r, bytes);
  }
  if (!upload || upload->finished || offset != (double)upload->used ||
      (bytes.type != ZX_ARRAY && bytes.type != ZX_STRING) || !bytes.heap->length ||
      bytes.heap->length > AUDIO_UPLOAD_CHUNK ||
      bytes.heap->length > upload->size - upload->used) {
    return 0;
  }
  size_t length = bytes.heap->length;
  unsigned char *out = upload->bytes + upload->used;
  for (size_t i = 0; i < length; i++) {
    if (bytes.type == ZX_STRING) {
      if (bytes.heap->text[i] > 255) {
        return 0;
      }
      out[i] = (unsigned char)bytes.heap->text[i];
      continue;
    }
    ZxValue byte = bytes.heap->items[i];
    if (byte.type != ZX_NUMBER || !(byte.number >= 0 && byte.number <= 255) ||
        floor(byte.number) != byte.number) {
      return 0;
    }
    out[i] = (unsigned char)byte.number;
  }
  upload->used += length;
  return 1;
}

static inline void audio_upload_dispose(AudioUploads *uploads) {
  for (int i = 0; i < AUDIO_UPLOAD_SLOTS; i++) {
    audio_upload_drop(&uploads->slots[i]);
  }
}
#endif
