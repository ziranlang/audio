#ifndef ZIRAN_AUDIO_WIRE_H
#define ZIRAN_AUDIO_WIRE_H

#include "../json/host.h"

static inline ZxValue audio_wire(ZxRuntime *r, ZxValue value) {
  ZiranJsonHostResult result = ziran_json_host_write(r, value);
  if (result.error) {
    zx_error("Audio protocol contains invalid JSON data: %s", result.error);
  }
  return result.value;
}

static inline ZxValue audio_read_reply(ZxRuntime *r, ZxValue text) {
  ZiranJsonHostResult result = ziran_json_host_read(r, text);
  if (result.error) {
    zx_error("Invalid audio protocol JSON at %zu: %s", result.offset, result.error);
  }
  return result.value;
}

#endif
