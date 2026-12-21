/* The Android sink against a fake AAudio that behaves like Android 9: a
   callback returning STOP is disabled for good and the stream stays STARTED.
   cc -Itests/stubs -I. tests/android-sink.c -lpthread */
#include <assert.h>
#include <dlfcn.h>
#include <stdio.h>
#include <string.h>

static void *fake_dlopen(const char *name, int flags);
static void *fake_dlsym(void *library, const char *name);
#define dlopen fake_dlopen
#define dlsym fake_dlsym
#define dlclose(library) ((void)(library))
#include "../android_sink.c"

static AAudioStream_dataCallback callback;
static void *callback_state;
static int state = AAUDIO_STREAM_STATE_OPEN;
static int starts, stops, callback_disabled;

static int32_t create_builder(AAudioStreamBuilder **builder) {
  *builder = (AAudioStreamBuilder *)1;
  return AAUDIO_OK;
}
static void ignore(AAudioStreamBuilder *builder, int32_t value) {
  (void)builder;
  (void)value;
}
static void set_data(AAudioStreamBuilder *builder, AAudioStream_dataCallback data,
                     void *user) {
  (void)builder;
  callback = data;
  callback_state = user;
}
static void set_error(AAudioStreamBuilder *builder, AAudioStream_errorCallback error,
                      void *user) {
  (void)builder;
  (void)error;
  (void)user;
}
static int32_t open_stream(AAudioStreamBuilder *builder, AAudioStream **stream) {
  (void)builder;
  *stream = (AAudioStream *)1;
  return AAUDIO_OK;
}
static int32_t request_start(AAudioStream *stream) {
  (void)stream;
  assert(state == AAUDIO_STREAM_STATE_OPEN || state == AAUDIO_STREAM_STATE_STOPPED);
  state = AAUDIO_STREAM_STATE_STARTED;
  starts++;
  return AAUDIO_OK;
}
static int32_t request_stop(AAudioStream *stream) {
  (void)stream;
  state = AAUDIO_STREAM_STATE_STOPPING;
  stops++;
  return AAUDIO_OK;
}
static aaudio_stream_state_t get_state(AAudioStream *stream) {
  (void)stream;
  return state;
}
static aaudio_result_t wait_state(AAudioStream *stream, aaudio_stream_state_t from,
                                  aaudio_stream_state_t *next, int64_t timeout) {
  (void)stream;
  (void)timeout;
  if (from != AAUDIO_STREAM_STATE_STOPPING) {
    return -1; /* a STARTED stream never changes state by itself */
  }
  *next = state = AAUDIO_STREAM_STATE_STOPPED;
  return AAUDIO_OK;
}
static int32_t close_stream(AAudioStream *stream) {
  (void)stream;
  return AAUDIO_OK;
}
static int32_t delete_builder(AAudioStreamBuilder *builder) {
  (void)builder;
  return AAUDIO_OK;
}
static const char *result_text(int32_t result) {
  (void)result;
  return "fake";
}

static void *fake_dlopen(const char *name, int flags) {
  (void)name;
  (void)flags;
  return (void *)1;
}

static void *fake_dlsym(void *library, const char *name) {
  (void)library;
  struct {
    const char *name;
    void *symbol;
  } symbols[] = {
      {"AAudio_createStreamBuilder", (void *)create_builder},
      {"AAudioStreamBuilder_setSampleRate", (void *)ignore},
      {"AAudioStreamBuilder_setChannelCount", (void *)ignore},
      {"AAudioStreamBuilder_setFormat", (void *)ignore},
      {"AAudioStreamBuilder_setPerformanceMode", (void *)ignore},
      {"AAudioStreamBuilder_setDataCallback", (void *)set_data},
      {"AAudioStreamBuilder_setErrorCallback", (void *)set_error},
      {"AAudioStreamBuilder_openStream", (void *)open_stream},
      {"AAudioStream_requestStart", (void *)request_start},
      {"AAudioStream_requestStop", (void *)request_stop},
      {"AAudioStream_getState", (void *)get_state},
      {"AAudioStream_waitForStateChange", (void *)wait_state},
      {"AAudioStream_close", (void *)close_stream},
      {"AAudioStreamBuilder_delete", (void *)delete_builder},
      {"AAudio_convertResultToText", (void *)result_text},
  };
  for (size_t i = 0; i < sizeof symbols / sizeof symbols[0]; i++) {
    if (!strcmp(name, symbols[i].name)) {
      return symbols[i].symbol;
    }
  }
  return NULL;
}

/* One run of Android's stream thread. */
static void tick(void) {
  float audio[480 * AUDIO_CHANNELS];
  if (state == AAUDIO_STREAM_STATE_STARTED && !callback_disabled &&
      callback((AAudioStream *)1, callback_state, audio, 480) ==
          AAUDIO_CALLBACK_RESULT_STOP) {
    callback_disabled = 1;
  }
}

int main(void) {
  Sink *sink;
  const char *problem;
  assert(sink_open(&sink, &problem));
  float block[480 * AUDIO_CHANNELS] = {0};
  for (int sound = 1; sound <= 4; sound++) {
    assert(sink_write(sink, block, 480 * AUDIO_CHANNELS));
    assert(state == AAUDIO_STREAM_STATE_STARTED && starts == sound);
    assert(!sink_park(sink)); /* still queued: keep playing */
    assert(stops == sound - 1);
    tick();
    tick(); /* an empty ring must not end the callback */
    assert(sink_park(sink));
    assert(stops == sound);
    assert(sink_park(sink) && stops == sound); /* parked once */
    assert(!callback_disabled && !sink_broken(sink));
  }
  sink_close(sink);
  puts("PASS android sink parks and restarts");
  return 0;
}
