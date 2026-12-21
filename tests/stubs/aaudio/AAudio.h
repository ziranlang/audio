/* The part of the NDK's AAudio header that android_sink.c uses, so the sink's
   stream handling can run on the host against a fake library. */
#ifndef ZIRAN_TEST_AAUDIO_H
#define ZIRAN_TEST_AAUDIO_H

#include <stdint.h>

typedef struct AAudioStreamStruct AAudioStream;
typedef struct AAudioStreamBuilderStruct AAudioStreamBuilder;
typedef int32_t aaudio_result_t;
typedef int32_t aaudio_stream_state_t;
typedef int32_t aaudio_data_callback_result_t;
typedef aaudio_data_callback_result_t (*AAudioStream_dataCallback)(AAudioStream *,
                                                                   void *, void *,
                                                                   int32_t);
typedef void (*AAudioStream_errorCallback)(AAudioStream *, void *, aaudio_result_t);

enum {
  AAUDIO_OK = 0,
  AAUDIO_CALLBACK_RESULT_CONTINUE = 0,
  AAUDIO_CALLBACK_RESULT_STOP = 1,
  AAUDIO_FORMAT_PCM_FLOAT = 2,
  AAUDIO_PERFORMANCE_MODE_LOW_LATENCY = 12,
  AAUDIO_STREAM_STATE_OPEN = 2,
  AAUDIO_STREAM_STATE_STARTING = 3,
  AAUDIO_STREAM_STATE_STARTED = 4,
  AAUDIO_STREAM_STATE_STOPPING = 9,
  AAUDIO_STREAM_STATE_STOPPED = 10,
};

#endif
