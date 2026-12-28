#include "stream-decode.h"

#include "decode.h"
#include "workspace.h"

#include <math.h>
#include <samplerate.h>
#include <sndfile.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define STREAM_PACKET_FRAMES 1024

struct AudioStream {
  struct FilesReader *reader;
  sf_count_t file_size, offset;
  SNDFILE *decoder;
  SF_INFO info;
  SRC_STATE *resampler;
  size_t cursor, available;
  sf_count_t remaining;
  int failed;
  float packet[STREAM_PACKET_FRAMES * AUDIO_CHANNELS];
};

static sf_count_t stream_size(void *data) {
  return ((AudioStream *)data)->file_size;
}

static sf_count_t stream_seek(sf_count_t offset, int origin, void *data) {
  AudioStream *stream = data;
  sf_count_t base;
  switch (origin) {
  case SEEK_SET:
    base = 0;
    break;
  case SEEK_CUR:
    base = stream->offset;
    break;
  case SEEK_END:
    base = stream->file_size;
    break;
  default:
    return -1;
  }
  if (offset < -base || offset > stream->file_size - base) {
    return -1;
  }
  return stream->offset = base + offset;
}

static sf_count_t stream_bytes(void *output, sf_count_t count, void *data) {
  AudioStream *stream = data;
  if (count <= 0 || stream->failed) {
    return 0;
  }
  sf_count_t left = stream->file_size - stream->offset;
  size_t wanted = (size_t)(count < left ? count : left);
  size_t copied = 0;
  while (copied < wanted) {
    size_t requested = wanted - copied;
    if (requested > FILES_READER_CHUNK) {
      requested = FILES_READER_CHUNK;
    }
    size_t length = 0;
    if (!files_reader_read(stream->reader, (size_t)stream->offset,
                           (unsigned char *)output + copied, requested, &length, NULL,
                           0) ||
        length != requested) {
      stream->failed = 1;
      break;
    }
    copied += length;
    stream->offset += (sf_count_t)length;
  }
  return (sf_count_t)copied;
}

static sf_count_t stream_write(const void *bytes, sf_count_t count, void *data) {
  (void)bytes;
  (void)count;
  (void)data;
  return 0;
}

static sf_count_t stream_tell(void *data) {
  return ((AudioStream *)data)->offset;
}

static int supported(int format) {
  int subtype = format & SF_FORMAT_SUBMASK;
  switch (format & SF_FORMAT_TYPEMASK) {
  case SF_FORMAT_OGG:
    return subtype == SF_FORMAT_OPUS || subtype == SF_FORMAT_VORBIS;
  case SF_FORMAT_MPEG:
    return subtype == SF_FORMAT_MPEG_LAYER_II || subtype == SF_FORMAT_MPEG_LAYER_III;
  case SF_FORMAT_FLAC:
    return 1;
  case SF_FORMAT_WAV:
  case SF_FORMAT_WAVEX:
    return subtype == SF_FORMAT_PCM_U8 || subtype == SF_FORMAT_PCM_16 ||
           subtype == SF_FORMAT_PCM_24 || subtype == SF_FORMAT_PCM_32 ||
           subtype == SF_FORMAT_FLOAT;
  default:
    return 0;
  }
}

AudioStream *audio_stream_open(FilesReader *source) {
  AudioStream *stream = calloc(1, sizeof *stream);
  if (!stream) {
    return NULL;
  }
  stream->reader = files_reader_clone(source, NULL, 0);
  size_t bytes = 0;
  if (!files_reader_size(stream->reader, &bytes, NULL, 0) || !bytes) {
    audio_stream_close(stream);
    return NULL;
  }
  stream->file_size = (sf_count_t)bytes;
  SF_VIRTUAL_IO io = {stream_size, stream_seek, stream_bytes, stream_write,
                      stream_tell};
  stream->decoder = sf_open_virtual(&io, SFM_READ, &stream->info, stream);
  const SF_INFO *info = &stream->info;
  if (!stream->decoder || stream->failed || !supported(info->format) ||
      info->frames <= 0 || !info->seekable || info->channels < 1 ||
      info->channels > AUDIO_CHANNELS || info->samplerate < 1000 ||
      info->samplerate > 384000) {
    audio_stream_close(stream);
    return NULL;
  }
  if (info->samplerate != AUDIO_RATE) {
    stream->resampler = src_new(SRC_SINC_FASTEST, AUDIO_CHANNELS, NULL);
    if (!stream->resampler) {
      audio_stream_close(stream);
      return NULL;
    }
  }
  stream->remaining = info->frames;
  return stream;
}

double audio_stream_duration(const AudioStream *stream) {
  return (double)stream->info.frames / stream->info.samplerate;
}

static void read_packet(AudioStream *stream) {
  sf_count_t frames = stream->remaining < STREAM_PACKET_FRAMES ? stream->remaining
                                                               : STREAM_PACKET_FRAMES;
  sf_count_t count = sf_readf_float(stream->decoder, stream->packet, frames);
  if (count != frames || sf_error(stream->decoder) != SF_ERR_NO_ERROR) {
    stream->failed = 1;
    return;
  }
  if (stream->info.channels == 1) {
    for (size_t i = (size_t)count; i > 0; i--) {
      float value = stream->packet[i - 1];
      stream->packet[(i - 1) * 2] = value;
      stream->packet[(i - 1) * 2 + 1] = value;
    }
  }
  for (size_t i = 0; i < (size_t)count * AUDIO_CHANNELS; i++) {
    if (!isfinite(stream->packet[i])) {
      stream->failed = 1;
      return;
    }
  }
  stream->remaining -= count;
  stream->available = (size_t)count;
  stream->cursor = 0;
}

size_t audio_stream_read(AudioStream *stream, float *output, size_t frames) {
  size_t written = 0;
  while (written < frames && !stream->failed) {
    if (stream->cursor == stream->available && stream->remaining > 0) {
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
                           .end_of_input = stream->remaining == 0,
                           .src_ratio = (double)AUDIO_RATE / stream->info.samplerate};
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

int audio_stream_failed(const AudioStream *stream) {
  return stream->failed;
}

int audio_stream_seek(AudioStream *stream, size_t frame) {
  long double source = (long double)frame * stream->info.samplerate / AUDIO_RATE;
  if (stream->failed || source > stream->info.frames) {
    return 0;
  }
  sf_count_t first = (sf_count_t)source;
  if (sf_seek(stream->decoder, first, SEEK_SET) != first ||
      (stream->resampler && src_reset(stream->resampler))) {
    stream->failed = 1;
    return 0;
  }
  stream->remaining = stream->info.frames - first;
  stream->cursor = stream->available = 0;
  return 1;
}

void audio_stream_close(AudioStream *stream) {
  if (!stream) {
    return;
  }
  if (stream->decoder) {
    sf_close(stream->decoder);
  }
  src_delete(stream->resampler);
  files_reader_dispose(stream->reader);
  free(stream);
}
