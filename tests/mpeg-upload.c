/* An uploaded MP2 or MP3 file becomes one streamed sound; damaged data gives none.
   From the SDK, with build/libzx.a, build as tests/queue-cache.c and run with a file.
 */
#include "../native.c"
#include <assert.h>

int main(int argc, char **argv) {
  assert(argc == 2);
  FILE *file = fopen(argv[1], "rb");
  assert(file && !fseek(file, 0, SEEK_END));
  size_t size = (size_t)ftell(file);
  rewind(file);
  Audio audio = {0};
  AudioUpload *upload = audio_upload_begin(&audio.uploads, (double)size);
  assert(upload && fread(upload->bytes, 1, size, file) == size);
  fclose(file);

  decode_upload(&audio, upload);
  Sound *sound = audio.sounds;
  assert(sound && sound->reader && sound->resource == upload->id &&
         !sound->pcm.samples);
  AudioStream *stream = audio_stream_open(sound->reader);
  assert(stream);
  float block[BLOCK_FRAMES * AUDIO_CHANNELS];
  size_t frames = 0, read;
  while ((read = audio_stream_read(stream, block, BLOCK_FRAMES))) {
    frames += read;
  }
  assert(!audio_stream_failed(stream));
  assert(frames + 2 >= sound->stream_frames && frames <= sound->stream_frames + 2);
  audio_stream_close(stream);
  free_sound(sound);
  audio.sounds = NULL;

  /* A valid first header without any audio frame. */
  memset(upload->bytes + 4, 0, size - 4);
  upload->size = 8;
  decode_upload(&audio, upload);
  assert(!audio.sounds);
  audio_upload_dispose(&audio.uploads);
  puts("mpeg upload ok");
}
