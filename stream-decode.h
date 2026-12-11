#ifndef ZIRAN_AUDIO_STREAM_DECODE_H
#define ZIRAN_AUDIO_STREAM_DECODE_H

#include <stddef.h>

typedef struct FilesReader FilesReader;
typedef struct AudioStream AudioStream;

/* The stream owns a reader of the same file. It can outlive the caller's
 * reader and workspace. Serialize calls on each stream. */
AudioStream *audio_stream_open(FilesReader *source);
double audio_stream_duration(const AudioStream *stream);
/* Output is 48 kHz stereo float. A short read denotes EOF or a failed
 * decode. Check audio_stream_failed before attempting to loop. */
size_t audio_stream_read(AudioStream *stream, float *output, size_t frames);
int audio_stream_failed(const AudioStream *stream);
/* Position in the 48 kHz output timeline, rounded down to a source frame. */
int audio_stream_seek(AudioStream *stream, size_t frame);
void audio_stream_close(AudioStream *stream);

#endif
