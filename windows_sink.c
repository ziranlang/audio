#include "windows_sink.h"
#include "decode.h"

#include <windows.h>
#include <mmsystem.h>
#include <math.h>
#include <stdint.h>
#include <stdlib.h>

enum { BUFFER_COUNT = 4, BUFFER_SAMPLES = 4096, OUTPUT_TIMEOUT = 5000 };

struct Sink {
  HANDLE ready;
  HWAVEOUT device;
  WAVEHDR buffers[BUFFER_COUNT];
  int16_t samples[BUFFER_COUNT][BUFFER_SAMPLES];
  unsigned next, prepared;
};

static int played(Sink *sink, WAVEHDR *buffer) {
  for (;;) {
    ResetEvent(sink->ready);
    if (!(buffer->dwFlags & WHDR_INQUEUE)) {
      return 1;
    }
    if (WaitForSingleObject(sink->ready, OUTPUT_TIMEOUT) != WAIT_OBJECT_0) {
      return 0;
    }
  }
}

int sink_open(Sink **out, const char **problem) {
  Sink *sink = calloc(1, sizeof *sink);
  if (!sink) {
    *problem = "out of memory";
    return 0;
  }
  sink->ready = CreateEventW(NULL, TRUE, FALSE, NULL);
  WAVEFORMATEX format = {.wFormatTag = WAVE_FORMAT_PCM,
                         .nChannels = AUDIO_CHANNELS,
                         .nSamplesPerSec = AUDIO_RATE,
                         .nAvgBytesPerSec =
                             AUDIO_RATE * AUDIO_CHANNELS * sizeof(int16_t),
                         .nBlockAlign = AUDIO_CHANNELS * sizeof(int16_t),
                         .wBitsPerSample = 16};
  if (!sink->ready ||
      waveOutOpen(&sink->device, WAVE_MAPPER, &format, (DWORD_PTR)sink->ready, 0,
                  CALLBACK_EVENT) != MMSYSERR_NOERROR) {
    *problem = "Windows audio output unavailable";
    sink_close(sink);
    return 0;
  }
  for (unsigned i = 0; i < BUFFER_COUNT; i++) {
    WAVEHDR *buffer = &sink->buffers[i];
    buffer->lpData = (char *)sink->samples[i];
    buffer->dwBufferLength = sizeof sink->samples[i];
    if (waveOutPrepareHeader(sink->device, buffer, sizeof *buffer) !=
        MMSYSERR_NOERROR) {
      *problem = "could not prepare Windows audio buffers";
      sink_close(sink);
      return 0;
    }
    sink->prepared++;
  }
  *out = sink;
  return 1;
}

int sink_write(Sink *sink, const float *block, size_t floats) {
  unsigned slot = sink->next;
  WAVEHDR *buffer = &sink->buffers[slot];
  if (!floats || floats > BUFFER_SAMPLES || floats % AUDIO_CHANNELS ||
      !played(sink, buffer)) {
    return 0;
  }
  for (size_t i = 0; i < floats; i++) {
    sink->samples[slot][i] = (int16_t)lrintf(block[i] * 32767.0f);
  }
  buffer->dwBufferLength = (DWORD)(floats * sizeof(int16_t));
  if (waveOutWrite(sink->device, buffer, sizeof *buffer) != MMSYSERR_NOERROR) {
    return 0;
  }
  sink->next = (slot + 1) % BUFFER_COUNT;
  return 1;
}

void sink_close(Sink *sink) {
  if (sink->device) {
    for (unsigned i = 0; i < sink->prepared; i++) {
      if (!played(sink, &sink->buffers[i])) {
        waveOutReset(sink->device);
        break;
      }
    }
    for (unsigned i = 0; i < sink->prepared; i++) {
      waveOutUnprepareHeader(sink->device, &sink->buffers[i], sizeof(WAVEHDR));
    }
    waveOutClose(sink->device);
  }
  if (sink->ready) {
    CloseHandle(sink->ready);
  }
  free(sink);
}
