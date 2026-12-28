#include "stream-decode.h"

#include "decode.h"
#include "workspace.h"

#include <math.h>
#include <media/NdkMediaCodec.h>
#include <media/NdkMediaExtractor.h>
#include <media/NdkMediaFormat.h>
#include <samplerate.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

enum { PACKET_FRAMES = 1024, RAW_BYTES = 65536, MICROS = 1000000 };

struct AudioStream {
  FilesReader *reader;
  AMediaExtractor *extractor;
  AMediaCodec *codec;
  SRC_STATE *resampler;
  int descriptor, rate, channels, encoding, sample_bytes;
  int input_end, output_end, failed;
  int64_t duration, skip_until;
  ssize_t output_buffer;
  const uint8_t *pcm;
  uint8_t *raw;
  size_t pcm_left, available, cursor, skip_frames;
  float packet[PACKET_FRAMES * AUDIO_CHANNELS];
};

static int pcm_format(AudioStream *stream, AMediaFormat *format) {
  int32_t encoding = 2;
  AMediaFormat_getInt32(format, "pcm-encoding", &encoding);
  switch (encoding) {
  case 3:
    stream->sample_bytes = 1;
    break;
  case 2:
    stream->sample_bytes = 2;
    break;
  case 21:
    stream->sample_bytes = 3;
    break;
  case 4:
  case 22:
    stream->sample_bytes = 4;
    break;
  default:
    return 0;
  }
  stream->encoding = encoding;
  return 1;
}

static int configure(AudioStream *stream, AMediaFormat *format, const char *mime) {
  int32_t channels, rate;
  if (!AMediaFormat_getInt32(format, AMEDIAFORMAT_KEY_CHANNEL_COUNT, &channels) ||
      !AMediaFormat_getInt32(format, AMEDIAFORMAT_KEY_SAMPLE_RATE, &rate) ||
      !AMediaFormat_getInt64(format, AMEDIAFORMAT_KEY_DURATION, &stream->duration) ||
      channels < 1 || channels > AUDIO_CHANNELS || rate < 1000 || rate > 384000 ||
      stream->duration <= 0) {
    return 0;
  }
  stream->channels = channels;
  stream->rate = rate;
  if (rate != AUDIO_RATE) {
    stream->resampler = src_new(SRC_SINC_FASTEST, AUDIO_CHANNELS, NULL);
    if (!stream->resampler) {
      return 0;
    }
  }
  if (!strcmp(mime, "audio/raw")) {
    stream->raw = malloc(RAW_BYTES);
    return stream->raw && pcm_format(stream, format);
  }
  stream->codec = AMediaCodec_createDecoderByType(mime);
  return stream->codec &&
         AMediaCodec_configure(stream->codec, format, NULL, NULL, 0) == AMEDIA_OK &&
         AMediaCodec_start(stream->codec) == AMEDIA_OK;
}

static int supported(const char *mime) {
  return !strcmp(mime, "audio/raw") || !strcmp(mime, "audio/mpeg") ||
         !strcmp(mime, "audio/mpeg-L2") || !strcmp(mime, "audio/flac") ||
         !strcmp(mime, "audio/vorbis") || !strcmp(mime, "audio/opus");
}

AudioStream *audio_stream_open(FilesReader *source) {
  AudioStream *stream = calloc(1, sizeof *stream);
  if (!stream) {
    return NULL;
  }
  stream->output_buffer = -1;
  stream->reader = files_reader_clone(source, NULL, 0);
  stream->descriptor = files_reader_duplicate_descriptor(stream->reader, NULL, 0);
  stream->extractor = AMediaExtractor_new();
  size_t length = 0;
  if (stream->descriptor >= 0 && stream->extractor &&
      files_reader_size(stream->reader, &length, NULL, 0) && length &&
      AMediaExtractor_setDataSourceFd(stream->extractor, stream->descriptor, 0,
                                      (off64_t)length) == AMEDIA_OK) {
    size_t count = AMediaExtractor_getTrackCount(stream->extractor);
    for (size_t i = 0; i < count; i++) {
      AMediaFormat *format = AMediaExtractor_getTrackFormat(stream->extractor, i);
      const char *mime;
      if (!format) {
        continue;
      }
      int found = AMediaFormat_getString(format, AMEDIAFORMAT_KEY_MIME, &mime) &&
                  supported(mime);
      int ready = found &&
                  AMediaExtractor_selectTrack(stream->extractor, i) == AMEDIA_OK &&
                  configure(stream, format, mime);
      AMediaFormat_delete(format);
      if (ready) {
        return stream;
      }
      if (found) {
        break;
      }
    }
  }
  audio_stream_close(stream);
  return NULL;
}

static void release_buffer(AudioStream *stream) {
  if (stream->output_buffer >= 0) {
    AMediaCodec_releaseOutputBuffer(stream->codec, (size_t)stream->output_buffer,
                                    false);
    stream->output_buffer = -1;
  }
  stream->pcm_left = 0;
}

static int feed_decoder(AudioStream *stream) {
  if (stream->input_end) {
    return 1;
  }
  ssize_t index = AMediaCodec_dequeueInputBuffer(stream->codec, 0);
  if (index < 0) {
    return index == AMEDIACODEC_INFO_TRY_AGAIN_LATER;
  }
  int64_t time = AMediaExtractor_getSampleTime(stream->extractor);
  stream->input_end = time < 0;
  size_t capacity = 0;
  uint8_t *data = AMediaCodec_getInputBuffer(stream->codec, (size_t)index, &capacity);
  ssize_t bytes = 0;
  if (!stream->input_end) {
    bytes =
        data ? AMediaExtractor_readSampleData(stream->extractor, data, capacity) : -1;
    if (bytes <= 0 || (size_t)bytes > capacity) {
      return 0;
    }
    AMediaExtractor_advance(stream->extractor);
  }
  return AMediaCodec_queueInputBuffer(stream->codec, (size_t)index, 0, (size_t)bytes,
                                      stream->input_end ? 0 : (uint64_t)time,
                                      stream->input_end
                                          ? AMEDIACODEC_BUFFER_FLAG_END_OF_STREAM
                                          : 0) == AMEDIA_OK;
}

static int codec_pcm(AudioStream *stream, int64_t *time) {
  for (int attempt = 0; attempt < 175; attempt++) {
    if (!feed_decoder(stream)) {
      return 0;
    }
    AMediaCodecBufferInfo info;
    ssize_t index = AMediaCodec_dequeueOutputBuffer(stream->codec, &info, 2000);
    if (index == AMEDIACODEC_INFO_TRY_AGAIN_LATER ||
        index == AMEDIACODEC_INFO_OUTPUT_BUFFERS_CHANGED) {
      continue;
    }
    if (index == AMEDIACODEC_INFO_OUTPUT_FORMAT_CHANGED) {
      AMediaFormat *format = AMediaCodec_getOutputFormat(stream->codec);
      int32_t channels, rate;
      int valid =
          format && pcm_format(stream, format) &&
          AMediaFormat_getInt32(format, AMEDIAFORMAT_KEY_CHANNEL_COUNT, &channels) &&
          AMediaFormat_getInt32(format, AMEDIAFORMAT_KEY_SAMPLE_RATE, &rate) &&
          channels == stream->channels && rate == stream->rate;
      if (format) {
        AMediaFormat_delete(format);
      }
      if (!valid) {
        return 0;
      }
      continue;
    }
    if (index < 0 || info.size < 0 || !stream->sample_bytes) {
      return 0;
    }
    stream->output_buffer = index;
    stream->output_end = (info.flags & AMEDIACODEC_BUFFER_FLAG_END_OF_STREAM) != 0;
    if (!info.size || (info.flags & AMEDIACODEC_BUFFER_FLAG_CODEC_CONFIG)) {
      release_buffer(stream);
      if (stream->output_end) {
        return 1;
      }
      continue;
    }
    /* The NDK's returned pointer already identifies the PCM range. On API
       levels through 35 its separate size result is unspecified. */
    stream->pcm = AMediaCodec_getOutputBuffer(stream->codec, (size_t)index, NULL);
    stream->pcm_left = (size_t)info.size;
    *time = info.presentationTimeUs;
    return stream->pcm != NULL;
  }
  return 0;
}

static int raw_pcm(AudioStream *stream, int64_t *time) {
  *time = AMediaExtractor_getSampleTime(stream->extractor);
  if (*time < 0) {
    stream->output_end = 1;
    return 1;
  }
  ssize_t bytes =
      AMediaExtractor_readSampleData(stream->extractor, stream->raw, RAW_BYTES);
  if (bytes <= 0 || bytes > RAW_BYTES) {
    return 0;
  }
  stream->pcm = stream->raw;
  stream->pcm_left = (size_t)bytes;
  AMediaExtractor_advance(stream->extractor);
  return 1;
}

static float pcm_sample(const uint8_t *data, int encoding, int width) {
  if (encoding == 3) {
    return ((int)data[0] - 128) / 128.0f;
  }
  uint32_t bits = 0;
  for (int byte = 0; byte < width; byte++) {
    bits |= (uint32_t)data[byte] << (byte * 8);
  }
  float sample;
  if (encoding == 4) {
    memcpy(&sample, &bits, sizeof sample);
  } else {
    unsigned shift = (4 - width) * 8;
    sample = (int32_t)(bits << shift) / 2147483648.0f;
  }
  return isfinite(sample) ? sample : 0;
}

static void read_packet(AudioStream *stream) {
  while (!stream->pcm_left && !stream->output_end) {
    release_buffer(stream);
    int64_t time = 0;
    int ready = stream->codec ? codec_pcm(stream, &time) : raw_pcm(stream, &time);
    size_t stride = (size_t)stream->sample_bytes * stream->channels;
    if (!ready || (stream->pcm_left && (!stride || stream->pcm_left % stride))) {
      stream->failed = 1;
      return;
    }
    if (stream->pcm_left && (stream->skip_frames || stream->skip_until > time)) {
      size_t possible = stream->pcm_left / stride;
      size_t skipped;
      if (stream->skip_frames) {
        skipped = stream->skip_frames < possible ? stream->skip_frames : possible;
        stream->skip_frames -= skipped;
      } else {
        double frames = (stream->skip_until - (double)time) * stream->rate / MICROS;
        skipped = frames >= possible ? possible : (size_t)ceil(frames);
      }
      stream->pcm += skipped * stride;
      stream->pcm_left -= skipped * stride;
    }
  }
  size_t stride = (size_t)stream->sample_bytes * stream->channels;
  size_t count = stream->pcm_left ? stream->pcm_left / stride : 0;
  stream->available = count < PACKET_FRAMES ? count : PACKET_FRAMES;
  stream->cursor = 0;
  for (size_t i = 0; i < stream->available; i++) {
    const uint8_t *data = stream->pcm + i * stride;
    float left = pcm_sample(data, stream->encoding, stream->sample_bytes);
    stream->packet[i * 2] = left;
    stream->packet[i * 2 + 1] =
        stream->channels == 1 ? left
                              : pcm_sample(data + stream->sample_bytes,
                                           stream->encoding, stream->sample_bytes);
  }
  if (stream->available) {
    stream->pcm += stream->available * stride;
    stream->pcm_left -= stream->available * stride;
  }
}

size_t audio_stream_read(AudioStream *stream, float *output, size_t frames) {
  size_t bytes;
  if (!files_reader_size(stream->reader, &bytes, NULL, 0)) {
    stream->failed = 1;
  }
  size_t written = 0;
  while (written < frames && !stream->failed) {
    if (stream->cursor == stream->available) {
      read_packet(stream);
      if (stream->failed) {
        break;
      }
    }
    size_t supplied = stream->available - stream->cursor;
    size_t room = frames - written;
    const float *input = stream->packet + stream->cursor * AUDIO_CHANNELS;
    float *samples = output + written * AUDIO_CHANNELS;
    if (!stream->resampler) {
      size_t count = supplied < room ? supplied : room;
      if (!count) {
        break;
      }
      memcpy(samples, input, count * AUDIO_CHANNELS * sizeof *samples);
      stream->cursor += count;
      written += count;
      continue;
    }
    SRC_DATA conversion = {.data_in = input,
                           .data_out = samples,
                           .input_frames = (long)supplied,
                           .output_frames = (long)room,
                           .end_of_input = stream->output_end && !stream->pcm_left,
                           .src_ratio = (double)AUDIO_RATE / stream->rate};
    if (src_process(stream->resampler, &conversion)) {
      stream->failed = 1;
      break;
    }
    stream->cursor += (size_t)conversion.input_frames_used;
    written += (size_t)conversion.output_frames_gen;
    if (!conversion.input_frames_used && !conversion.output_frames_gen) {
      stream->failed = supplied != 0;
      break;
    }
  }
  return written;
}

double audio_stream_duration(const AudioStream *stream) {
  return (double)stream->duration / MICROS;
}

int audio_stream_failed(const AudioStream *stream) {
  return stream->failed;
}

int audio_stream_seek(AudioStream *stream, size_t frame) {
  double time = (double)frame * MICROS / AUDIO_RATE;
  if (stream->failed || time > stream->duration) {
    return 0;
  }
  release_buffer(stream);
  /* Give compressed decoders earlier frames for priming before the range. */
  int64_t preroll = time > 100000 ? (int64_t)time - 100000 : 0;
  if (AMediaExtractor_seekTo(stream->extractor, preroll,
                             AMEDIAEXTRACTOR_SEEK_PREVIOUS_SYNC) != AMEDIA_OK ||
      (stream->codec && AMediaCodec_flush(stream->codec) != AMEDIA_OK) ||
      (stream->resampler && src_reset(stream->resampler))) {
    stream->failed = 1;
    return 0;
  }
  /* A seek from the beginning can count the emitted samples directly. Some
     codecs trim priming samples but retain their original timestamps. */
  stream->skip_frames = preroll == 0 ? (size_t)ceil(time * stream->rate / MICROS) : 0;
  stream->skip_until = preroll == 0 ? 0 : (int64_t)time;
  stream->available = stream->cursor = 0;
  stream->input_end = stream->output_end = 0;
  return 1;
}

void audio_stream_close(AudioStream *stream) {
  if (!stream) {
    return;
  }
  if (stream->codec) {
    release_buffer(stream);
    AMediaCodec_delete(stream->codec);
  }
  if (stream->extractor) {
    AMediaExtractor_delete(stream->extractor);
  }
  if (stream->descriptor >= 0) {
    close(stream->descriptor);
  }
  src_delete(stream->resampler);
  files_reader_dispose(stream->reader);
  free(stream->raw);
  free(stream);
}
