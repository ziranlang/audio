#ifndef ZIRAN_AUDIO_WINDOWS_SINK_H
#define ZIRAN_AUDIO_WINDOWS_SINK_H

#include <stddef.h>

typedef struct Sink Sink;

int sink_open(Sink **out, const char **problem);
int sink_write(Sink *sink, const float *block, size_t floats);
void sink_close(Sink *sink);

#endif
