#include "protocol.h"
#include "web-playback.h"
#include <math.h>
#include <stdlib.h>
#include <string.h>

struct WebAudioVoice {
  WebAudioVoice *next;
  double id, duration, started, offset, end, next_cycle, rate, base;
  unsigned generation;
  size_t count;
  int loop, paused, streamed, media, media_loop;
  double media_first;
  WebAudioClip clips[];
};

ZxValue zx_audio_web_effect(WebAudio host, const char *name, const double *args,
                            size_t count) {
  ZxValue values[9];
  values[0] = zx_utf8(host.runtime, name);
  for (size_t i = 0; i < count; i++) {
    values[i + 1] = zx_number(args[i]);
  }
  return zx_call(host.runtime, host.callback, values, count + 1);
}

static int effect(WebAudio host, const char *name, const double *args, size_t count) {
  return zx_truth(zx_audio_web_effect(host, name, args, count));
}

static double clock_position(WebAudio host, const char *name, double id) {
  ZxValue result = zx_audio_web_effect(host, name, &id, 1);
  return result.type == ZX_NUMBER ? result.number : 0;
}

static WebAudioVoice **voice_link(WebAudioVoice **voices, double id) {
  while (*voices && (*voices)->id != id) {
    voices = &(*voices)->next;
  }
  return voices;
}

int zx_audio_web_playing(WebAudioVoice *voices, double id) {
  WebAudioVoice *v = *voice_link(&voices, id);
  return v && !v->paused;
}

static void clear(WebAudio host, WebAudioVoice *voice) {
  voice->generation++;
  voice->media = voice->media_loop = 0;
  effect(host, "clear", &voice->id, 1);
}

static void release(WebAudio host, WebAudioVoice **link) {
  WebAudioVoice *voice = *link;
  *link = voice->next;
  effect(host, "release", &voice->id, 1);
  free(voice);
}

static int buffer(WebAudio host, WebAudioVoice *voice, const WebAudioClip *clip,
                  double time, double start, double duration, int ended, int loop) {
  return effect(host, "buffer",
                (double[]){voice->id, voice->generation, (double)clip->sound, time,
                           start, duration, ended,
                           loop ? (double)clip->first / AUDIO_RATE : -1},
                8);
}

static int timer(WebAudio host, WebAudioVoice *voice, double time, double stop) {
  return effect(host, "timer", (double[]){voice->id, voice->generation, time, stop}, 4);
}

static int cycle(WebAudio host, WebAudioVoice *voice, double time, double offset) {
  double position = 0;
  for (size_t i = 0; i < voice->count; i++) {
    const WebAudioClip *clip = &voice->clips[i];
    double length = (double)clip->frames / AUDIO_RATE;
    if (clip->sound >= 0 && position + length > offset) {
      double skip = fmax(offset - position, 0);
      if (!buffer(host, voice, clip, time + fmax(position - offset, 0) / voice->rate,
                  (double)clip->first / AUDIO_RATE + skip, length - skip, 0, 0)) {
        return 0;
      }
    }
    position += length;
  }
  /* A silent timed node also covers any gaps and the end of a sequence. */
  return timer(host, voice, time, time + (voice->duration - offset) / voice->rate);
}

static int stream_clip(WebAudio host, WebAudioVoice *voice) {
  double position = 0;
  for (size_t i = 0; i < voice->count; i++) {
    const WebAudioClip *clip = &voice->clips[i];
    double length = (double)clip->frames / AUDIO_RATE;
    double end = position + length;
    if (end - voice->offset < 0.5 / AUDIO_RATE) {
      position = end;
      continue;
    }
    double skip = fmax(voice->offset - position, 0);
    double from = (double)clip->first / AUDIO_RATE + skip;
    voice->end = end;
    voice->started = clock_position(host, "clock", voice->id);
    if (clip->stream) {
      voice->media = 1;
      voice->media_first = from;
      voice->media_loop = voice->loop && voice->count == 1 && clip->whole;
      double finish =
          clip->whole ? -1 : ((double)clip->first + clip->frames) / AUDIO_RATE;
      return effect(host, "media",
                    (double[]){voice->id, voice->generation, (double)clip->sound, from,
                               finish, voice->media_loop},
                    6);
    }
    return clip->sound >= 0
               ? buffer(host, voice, clip, voice->started, from, length - skip, 1, 0)
               : timer(host, voice, voice->started,
                       voice->started + (length - skip) / voice->rate);
  }
  return 0;
}

static int queue_cycle(WebAudio host, WebAudioVoice *voice) {
  double now = clock_position(host, "clock", voice->id), offset = 0;
  if (voice->next_cycle < now) {
    /* A suspended page can resume partway through the next cycle. */
    offset = fmod((now - voice->next_cycle) * voice->rate, voice->duration);
    voice->next_cycle = now;
  }
  double start = voice->next_cycle;
  voice->next_cycle += (voice->duration - offset) / voice->rate;
  return cycle(host, voice, start, offset);
}

static int start(WebAudio host, WebAudioVoice *voice) {
  if (voice->streamed) {
    return stream_clip(host, voice);
  }
  voice->started = clock_position(host, "clock", voice->id) + 0.005;
  if (!voice->loop) {
    return cycle(host, voice, voice->started, voice->offset);
  }
  const WebAudioClip *clip = voice->clips;
  if (voice->count == 1) {
    double first = (double)clip->first / AUDIO_RATE;
    return clip->sound < 0 ||
           buffer(host, voice, clip, voice->started, first + voice->offset,
                  first + (double)clip->frames / AUDIO_RATE, 0, 1);
  }
  voice->next_cycle = voice->started + (voice->duration - voice->offset) / voice->rate;
  return cycle(host, voice, voice->started, voice->offset) && queue_cycle(host, voice);
}

int zx_audio_web_play(WebAudio host, WebAudioVoice **voices, double id, double volume,
                      int loop, int paused, const WebAudioClip *clips, size_t count) {
  WebAudioVoice *voice = calloc(1, sizeof *voice + count * sizeof *clips);
  if (!voice || !effect(host, "voice", (double[]){id, volume}, 2)) {
    free(voice);
    return 0;
  }
  *voice = (WebAudioVoice){.next = *voices,
                           .rate = 1,
                           .id = id,
                           .count = count,
                           .loop = loop,
                           .paused = paused};
  memcpy(voice->clips, clips, count * sizeof *clips);
  for (size_t i = 0; i < count; i++) {
    voice->duration += clips[i].frames;
    voice->streamed |= clips[i].stream;
  }
  voice->duration /= AUDIO_RATE;
  *voices = voice;
  if (!paused && !start(host, voice)) {
    release(host, voices);
    return 0;
  }
  return 1;
}

void zx_audio_web_control(WebAudio host, WebAudioVoice **voices, const char *op,
                          double id, double volume) {
  if (!strcmp(op, "stopAll")) {
    while (*voices) {
      release(host, voices);
    }
    return;
  }
  WebAudioVoice **link = voice_link(voices, id), *voice = *link;
  if (!voice) {
    return;
  }
  if (!strcmp(op, "stop")) {
    release(host, link);
  } else if (!strcmp(op, "volume")) {
    effect(host, "volume", (double[]){id, volume}, 2);
  } else if (!strcmp(op, "pause") && !voice->paused) {
    if (voice->media_loop) {
      voice->offset = clock_position(host, "mediaTime", id);
    } else {
      double time =
          voice->media
              ? clock_position(host, "mediaTime", id) - voice->media_first
              : (clock_position(host, "clock", id) - voice->started) * voice->rate;
      voice->offset += fmax(time, 0);
    }
    if (voice->loop) {
      voice->offset = fmod(voice->offset, voice->duration);
    } else if (voice->offset >= voice->duration) {
      release(host, link);
      return;
    }
    voice->paused = 1;
    clear(host, voice);
  } else if (!strcmp(op, "resume") && voice->paused) {
    voice->paused = 0;
    if (!start(host, voice)) {
      release(host, link);
    }
  }
}

/* Offsets are always in media seconds, independent of the device clock. */
static double cursor(WebAudio host, WebAudioVoice *voices, double id) {
  WebAudioVoice *v = *voice_link(&voices, id);
  if (!v) {
    return -1;
  }
  double offset = v->offset;
  if (!v->paused) {
    if (v->media) {
      offset += fmax(0, clock_position(host, "mediaTime", id) - v->media_first);
    } else {
      offset += fmax(0, clock_position(host, "clock", id) - v->started) * v->rate;
    }
  }
  return v->loop ? fmod(offset, v->duration) : fmin(offset, v->duration);
}

double zx_audio_web_tell(WebAudio host, WebAudioVoice *voices, double id) {
  WebAudioVoice *voice = *voice_link(&voices, id);
  return voice ? voice->base + cursor(host, voices, id) : -1;
}

int zx_audio_web_adjust(WebAudio host, WebAudioVoice **voices, double id,
                        double seconds, double rate, int loop) {
  WebAudioVoice **link = voice_link(voices, id), *v = *link;
  if (!v) {
    return 0;
  }
  if (seconds < 0 && (!(rate > 0) || rate == v->rate) &&
      (loop < 0 || loop == v->loop)) {
    return 1;
  }
  if (seconds < 0) {
    seconds = cursor(host, *voices, id);
  }
  if (loop >= 0) {
    v->loop = loop;
  }
  v->offset = fmin(v->duration, seconds);
  if (rate > 0) {
    v->rate = rate;
  }
  if (v->paused) {
    return 1;
  }
  clear(host, v);
  if (!start(host, v)) {
    release(host, link);
    return 0;
  }
  return 1;
}

int zx_audio_web_seek(WebAudio host, WebAudioVoice **voices, double id,
                      double seconds) {
  WebAudioVoice *voice = *voice_link(voices, id);
  if (!voice) {
    return 0;
  }
  voice->base = 0;
  return zx_audio_web_adjust(host, voices, id, seconds, 0, -1);
}

size_t zx_audio_web_active(WebAudioVoice *voices, double *out, size_t capacity) {
  size_t n = 0;
  for (WebAudioVoice *v = voices; v; v = v->next) {
    if (!v->paused) {
      if (n < capacity) {
        out[n] = v->id;
      }
      n++;
    }
  }
  return n;
}

int zx_audio_web_append(WebAudio host, WebAudioVoice **voices, double id,
                        const WebAudioClip *clips, size_t count) {
  WebAudioVoice **link = voice_link(voices, id), *v = *link;
  if (!v || v->streamed || v->loop || !count || count > AUDIO_MAX_PARTS) {
    return 0;
  }
  double position = cursor(host, *voices, id), removed = 0;
  size_t done = 0;
  while (done < v->count && position >= v->clips[done].frames / (double)AUDIO_RATE) {
    double duration = v->clips[done++].frames / (double)AUDIO_RATE;
    position -= duration;
    removed += duration;
  }
  size_t remain = v->count - done;
  if (remain + count > AUDIO_MAX_PARTS) {
    return 0;
  }
  WebAudioVoice *next = malloc(sizeof *v + (remain + count) * sizeof *clips);
  if (!next) {
    return 0;
  }
  *next = *v;
  next->base += removed;
  next->count = remain + count;
  next->duration = 0;
  memcpy(next->clips, v->clips + done, remain * sizeof *clips);
  memcpy(next->clips + remain, clips, count * sizeof *clips);
  for (size_t i = 0; i < next->count; i++) {
    next->duration += next->clips[i].frames / (double)AUDIO_RATE;
  }
  free(v);
  *link = next;
  return zx_audio_web_adjust(host, voices, id, position, 0, -1) ? (int)next->count : 0;
}

void zx_audio_web_ended(WebAudio host, WebAudioVoice **voices, double id,
                        double generation, int failed) {
  WebAudioVoice **link = voice_link(voices, id), *voice = *link;
  if (!voice || voice->paused || voice->generation != generation) {
    return;
  }
  if (!failed && voice->streamed) {
    clear(host, voice);
    voice->offset = voice->end;
    if (voice->duration - voice->offset < 0.5 / AUDIO_RATE && voice->loop) {
      voice->offset = 0;
    }
    failed = !stream_clip(host, voice);
  } else if (!failed && voice->loop) {
    failed = !queue_cycle(host, voice);
  } else {
    failed = 1;
  }
  if (failed) {
    release(host, link);
  }
}

void zx_audio_web_unload(WebAudio host, WebAudioVoice **voices, uint32_t id) {
  while (*voices) {
    WebAudioVoice *voice = *voices;
    size_t i = 0;
    while (i < voice->count && voice->clips[i].sound != id) {
      i++;
    }
    if (i < voice->count) {
      release(host, voices);
    } else {
      voices = &voice->next;
    }
  }
}

/* WebAudio acquires buffer contents at start. Rebuild affected sources at
 * their current positions after an in-place PCM edit, preserving each alias. */
void zx_audio_web_refresh_sound(WebAudio host, WebAudioVoice **voices, uint32_t id) {
  WebAudioVoice *voice = *voices;
  while (voice) {
    WebAudioVoice *next = voice->next;
    int uses = 0;
    for (size_t i = 0; i < voice->count; i++) {
      uses |= voice->clips[i].sound == id;
    }
    if (uses && !voice->paused) {
      double position = cursor(host, *voices, voice->id);
      zx_audio_web_adjust(host, voices, voice->id, position, 0, -1);
    }
    voice = next;
  }
}

void zx_audio_web_free_voices(WebAudioVoice *voices) {
  while (voices) {
    WebAudioVoice *next = voices->next;
    free(voices);
    voices = next;
  }
}
