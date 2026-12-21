/* AAudio output for the Android audio service. Android only exposes
   libaaudio.so from API 26, so every entry point is resolved with dlsym at
   open time; on older devices the sink reports itself unavailable and the
   service keeps running without sound. The mixer thread writes 480-frame
   blocks into a ring buffer and the stream callback drains it. */
#include "android_sink.h"

#include <aaudio/AAudio.h>
#include <dlfcn.h>
#include <pthread.h>
#include <stdio.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#define RING_FRAMES 4608
#define RING_FLOATS (RING_FRAMES * AUDIO_CHANNELS)

typedef int32_t (*CreateBuilder)(AAudioStreamBuilder **);
typedef void (*SetSampleRate)(AAudioStreamBuilder *, int32_t);
typedef void (*SetChannelCount)(AAudioStreamBuilder *, int32_t);
typedef void (*SetFormat)(AAudioStreamBuilder *, int32_t);
typedef void (*SetPerformanceMode)(AAudioStreamBuilder *, int32_t);
typedef void (*SetDataCallback)(AAudioStreamBuilder *, AAudioStream_dataCallback,
                                void *);
typedef void (*SetErrorCallback)(AAudioStreamBuilder *, AAudioStream_errorCallback,
                                 void *);
typedef int32_t (*OpenStream)(AAudioStreamBuilder *, AAudioStream **);
typedef int32_t (*RequestStart)(AAudioStream *);
typedef int32_t (*RequestStop)(AAudioStream *);
typedef aaudio_stream_state_t (*GetState)(AAudioStream *);
typedef aaudio_result_t (*WaitState)(AAudioStream *, aaudio_stream_state_t,
                                     aaudio_stream_state_t *, int64_t);
typedef int32_t (*CloseStream)(AAudioStream *);
typedef int32_t (*DeleteBuilder)(AAudioStreamBuilder *);
typedef const char *(*ResultText)(int32_t);

struct Sink {
  pthread_mutex_t lock;
  pthread_cond_t space;
  float ring[RING_FLOATS];
  size_t read_at, write_at, queued;
  AAudioStream *stream;
  int broken, running;
};

static void enter(Sink *sink) {
  pthread_mutex_lock(&sink->lock);
}

static void leave(Sink *sink) {
  pthread_cond_signal(&sink->space);
  pthread_mutex_unlock(&sink->lock);
}

/* The stream thread: drain the ring, silence any underrun. Never blocks or
   allocates, so it is safe for the realtime audio path. It always continues:
   some Android releases (9 among them) disable a callback that returns STOP
   and leave the stream STARTED for good, so only the mixer parks it. */
static aaudio_data_callback_result_t drain(AAudioStream *stream, void *state,
                                           void *audio, int32_t frames) {
  (void)stream;
  Sink *sink = state;
  float *data = audio;
  enter(sink);
  size_t want = (size_t)frames * AUDIO_CHANNELS;
  size_t give = want < sink->queued ? want : sink->queued;
  for (size_t i = 0; i < give; i++) {
    data[i] = sink->ring[sink->read_at];
    sink->read_at = sink->read_at + 1 == RING_FLOATS ? 0 : sink->read_at + 1;
  }
  sink->queued -= give;
  for (size_t i = give; i < want; i++) {
    data[i] = 0;
  }
  leave(sink);
  return AAUDIO_CALLBACK_RESULT_CONTINUE;
}

static void disconnected(AAudioStream *stream, void *state, aaudio_result_t error) {
  (void)stream;
  (void)error;
  Sink *sink = state;
  enter(sink);
  sink->broken = 1;
  leave(sink);
}

static struct {
  void *library;
  CreateBuilder create;
  SetSampleRate rate;
  SetChannelCount channels;
  SetFormat format;
  SetPerformanceMode performance;
  SetDataCallback data;
  SetErrorCallback error;
  OpenStream open;
  RequestStart start;
  RequestStop stop;
  GetState state;
  WaitState wait;
  CloseStream close;
  DeleteBuilder delete_builder;
  ResultText text;
} aaudio;

static int resolve(void) {
  if (aaudio.library) {
    return 1;
  }
  void *library = dlopen("libaaudio.so", RTLD_NOW | RTLD_LOCAL);
  if (!library) {
    return 0;
  }

  struct {
    const char *name;
    void **slot;
  } want[] = {
      {"AAudio_createStreamBuilder", (void **)&aaudio.create},
      {"AAudioStreamBuilder_setSampleRate", (void **)&aaudio.rate},
      {"AAudioStreamBuilder_setChannelCount", (void **)&aaudio.channels},
      {"AAudioStreamBuilder_setFormat", (void **)&aaudio.format},
      {"AAudioStreamBuilder_setPerformanceMode", (void **)&aaudio.performance},
      {"AAudioStreamBuilder_setDataCallback", (void **)&aaudio.data},
      {"AAudioStreamBuilder_setErrorCallback", (void **)&aaudio.error},
      {"AAudioStreamBuilder_openStream", (void **)&aaudio.open},
      {"AAudioStream_requestStart", (void **)&aaudio.start},
      {"AAudioStream_requestStop", (void **)&aaudio.stop},
      {"AAudioStream_getState", (void **)&aaudio.state},
      {"AAudioStream_waitForStateChange", (void **)&aaudio.wait},
      {"AAudioStream_close", (void **)&aaudio.close},
      {"AAudioStreamBuilder_delete", (void **)&aaudio.delete_builder},
      {"AAudio_convertResultToText", (void **)&aaudio.text},
  };

  for (size_t i = 0; i < sizeof want / sizeof want[0]; i++) {
    void *symbol = dlsym(library, want[i].name);
    if (!symbol) {
      dlclose(library);
      return 0;
    }
    *want[i].slot = symbol;
  }
  aaudio.library = library;
  return 1;
}

int sink_open(Sink **out, const char **problem) {
  *out = NULL;
  *problem = NULL;
  if (!resolve()) {
    *problem = "unavailable";
    return 0;
  }
  Sink *sink = calloc(1, sizeof *sink);
  if (!sink) {
    *problem = "memory";
    return 0;
  }
  pthread_mutex_init(&sink->lock, NULL);
  pthread_cond_init(&sink->space, NULL);
  AAudioStreamBuilder *builder = NULL;
  int32_t result = aaudio.create(&builder);
  AAudioStream *stream = NULL;
  if (result == AAUDIO_OK) {
    aaudio.rate(builder, AUDIO_RATE);
    aaudio.channels(builder, AUDIO_CHANNELS);
    aaudio.format(builder, AAUDIO_FORMAT_PCM_FLOAT);
    aaudio.performance(builder, AAUDIO_PERFORMANCE_MODE_LOW_LATENCY);
    aaudio.data(builder, drain, sink);
    aaudio.error(builder, disconnected, sink);
    result = aaudio.open(builder, &stream);
  }
  if (builder) {
    aaudio.delete_builder(builder);
  }
  // Opening a paused or empty voice must not start realtime callbacks.
  sink->stream = stream;
  if (result != AAUDIO_OK) {
    if (stream) {
      aaudio.close(stream);
    }
    pthread_mutex_destroy(&sink->lock);
    pthread_cond_destroy(&sink->space);
    free(sink);
    static char message[96];
    snprintf(message, sizeof message, "AAudio: %s", aaudio.text(result));
    *problem = message;
    return 0;
  }
  *out = sink;
  return 1;
}

/* Only the mixer writes, parks and restarts; close follows its join. A parked
   stream may still be STOPPING. Never wait under the callback mutex or
   requestStart until STOPPED is observed. */
static int restart(Sink *sink) {
  aaudio_stream_state_t state = aaudio.state(sink->stream);
  while (state != AAUDIO_STREAM_STATE_OPEN && state != AAUDIO_STREAM_STATE_STOPPED) {
    if (state != AAUDIO_STREAM_STATE_STARTED && state != AAUDIO_STREAM_STATE_STARTING &&
        state != AAUDIO_STREAM_STATE_STOPPING) {
      return 0;
    }
    aaudio_stream_state_t next;
    if (aaudio.wait(sink->stream, state, &next, 1000000000) != AAUDIO_OK) {
      return 0;
    }
    state = next;
  }
  return aaudio.start(sink->stream) == AAUDIO_OK;
}

int sink_park(Sink *sink) {
  enter(sink);
  int draining = !sink->broken && sink->queued > 0;
  int stop = !sink->broken && !draining && sink->running;
  if (stop) {
    sink->running = 0;
  }
  leave(sink);
  /* requestStop plays out what the callback already handed to Android. */
  if (stop && aaudio.stop(sink->stream) != AAUDIO_OK) {
    enter(sink);
    sink->broken = 1;
    leave(sink);
  }
  return !draining;
}

int sink_write(Sink *sink, const float *block, size_t floats) {
  enter(sink);
  while (sink->queued + floats > RING_FLOATS && !sink->broken) {
    struct timespec until;
    clock_gettime(CLOCK_REALTIME, &until);
    until.tv_nsec += 100000000;
    if (until.tv_nsec >= 1000000000) {
      until.tv_sec += 1;
      until.tv_nsec -= 1000000000;
    }
    pthread_cond_timedwait(&sink->space, &sink->lock, &until);
  }
  if (sink->broken) {
    leave(sink);
    return 0;
  }
  for (size_t i = 0; i < floats; i++) {
    sink->ring[sink->write_at] = block[i];
    sink->write_at = sink->write_at + 1 == RING_FLOATS ? 0 : sink->write_at + 1;
  }
  sink->queued += floats;
  int start = !sink->running;
  sink->running = 1;
  leave(sink);
  if (start && !restart(sink)) {
    enter(sink);
    sink->broken = 1;
    leave(sink);
    return 0;
  }
  return 1;
}

void sink_close(Sink *sink) {
  if (!sink) {
    return;
  }
  enter(sink);
  sink->broken = 1;
  AAudioStream *stream = sink->stream;
  sink->stream = NULL;
  leave(sink);
  if (stream) {
    aaudio.stop(stream);
    /* close() waits for the callbacks to return, so the mutex stays valid
       until the stream thread is really gone. */
    aaudio.close(stream);
  }
  pthread_mutex_destroy(&sink->lock);
  pthread_cond_destroy(&sink->space);
  free(sink);
}

int sink_broken(Sink *sink) {
  if (!sink) {
    return 1;
  }
  enter(sink);
  int broken = sink->broken;
  leave(sink);
  return broken;
}
