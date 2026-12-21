#ifndef ZIRAN_AUDIO_ANDROID_SINK_H
#define ZIRAN_AUDIO_ANDROID_SINK_H

#include "decode.h"

#include <stddef.h>

/* AAudio output for the Android audio service. The mixer thread pushes 48 kHz
   stereo float blocks; the stream's callback drains the ring buffer. The
   library loads at run time, because libaaudio exists only on API 26+. */

typedef struct Sink Sink;

/* Opens the output stream. Returns 0 and a static problem string on failure. */
int sink_open(Sink **out, const char **problem);

/* Writes one interleaved block; blocks while the ring is full. */
int sink_write(Sink *sink, const float *block, size_t floats);

/* Stop the stream of an idle mixer so callbacks sleep until the next write.
   Returns 0 while queued samples are still draining; ask again shortly. */
int sink_park(Sink *sink);

/* Stops and frees the stream after the mixer has joined. */
void sink_close(Sink *sink);

/* Nonzero after the stream disconnected or the device never had AAudio. */
int sink_broken(Sink *sink);

#endif
