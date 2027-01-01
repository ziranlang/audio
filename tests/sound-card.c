/* A sound card for tests, in place of the one of the computer: nothing can be heard.
 *
 *   cc -shared -fPIC sound-card.c -o libsoundcard.so
 *   SOUND_CARD=heard.f32 LD_PRELOAD=./libsoundcard.so ziran run app.zx
 *
 * It writes the stereo float samples of the mix to the file SOUND_CARD at their real
 * speed, and silence while nothing plays. Its microphone gives 16-bit samples that
 * count 0, 1, 2, ... up to 9999. */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <time.h>

typedef struct {
  int format;
  uint32_t rate;
  uint8_t channels;
} Format;

typedef struct pa_simple {
  FILE *heard;
  double rate, frames;
  size_t width;
  struct timespec start;
  int16_t next;
} pa_simple;

enum { PLAYBACK = 1, SIGNED_16 = 3 };

pa_simple *pa_simple_new(const char *server, const char *name, int direction,
                         const char *device, const char *stream, const Format *format,
                         const void *map, const void *buffer, int *error) {
  (void)server, (void)name, (void)device, (void)stream, (void)map, (void)buffer;
  const char *path = getenv("SOUND_CARD");
  pa_simple *card = calloc(1, sizeof *card);
  if (!card || (direction != PLAYBACK && format->format != SIGNED_16)) {
    *error = 1;
    free(card);
    return NULL;
  }
  card->heard = direction == PLAYBACK && path ? fopen(path, "wb") : NULL;
  card->rate = format->rate;
  card->width = format->channels * (format->format == SIGNED_16 ? 2 : 4);
  clock_gettime(CLOCK_MONOTONIC, &card->start);
  return card;
}

/* The seconds until the card has played or recorded everything so far. */
static double left(const pa_simple *card) {
  struct timespec now;
  clock_gettime(CLOCK_MONOTONIC, &now);
  return card->frames / card->rate - (double)(now.tv_sec - card->start.tv_sec) -
         (double)(now.tv_nsec - card->start.tv_nsec) / 1e9;
}

/* A card that was idle played silence. A writer that is only late did not pause. */
static void rest(pa_simple *card) {
  double silent = -left(card);
  if (silent < 0.05) {
    return;
  }
  for (long frames = (long)(silent * card->rate); frames > 0; frames--) {
    card->frames++;
    for (size_t i = 0; card->heard && i < card->width; i++) {
      fputc(0, card->heard);
    }
  }
}

static void pace(pa_simple *card, size_t bytes) {
  card->frames += (double)(bytes / card->width);
  double seconds = left(card);
  if (seconds > 0) {
    struct timespec pause = {(time_t)seconds,
                             (long)((seconds - (double)(time_t)seconds) * 1e9)};
    nanosleep(&pause, NULL);
  }
}

int pa_simple_write(pa_simple *card, const void *data, size_t bytes, int *error) {
  (void)error;
  rest(card);
  if (card->heard) {
    fwrite(data, 1, bytes, card->heard);
    fflush(card->heard);
  }
  pace(card, bytes);
  return 0;
}

int pa_simple_read(pa_simple *card, void *data, size_t bytes, int *error) {
  (void)error;
  rest(card);
  int16_t *samples = data;
  for (size_t i = 0; i < bytes / 2; i++) {
    samples[i] = card->next;
    card->next = (int16_t)((card->next + 1) % 10000);
  }
  pace(card, bytes);
  return 0;
}

int pa_simple_drain(pa_simple *card, int *error) {
  (void)card, (void)error;
  return 0;
}

int pa_simple_flush(pa_simple *card, int *error) {
  (void)card, (void)error;
  return 0;
}

void pa_simple_free(pa_simple *card) {
  if (card->heard) {
    fclose(card->heard);
  }
  free(card);
}
