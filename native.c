/*
 * The native audio service: decodes imported sounds once, mixes every
 * playing voice in its own thread and writes 48 kHz stereo float to
 * the platform's sound output (PulseAudio, or AAudio on Android). The output
 * stream opens on the first sound, so silent programs never touch audio.
 * The service also carries spatial audio: listener and source placement,
 * distance models, doppler, direct filters, effect buses and microphone
 * recording through a capture stream on the same platform sink.
 */
#include "protocol.h"
#include "mix.h"
#include "stream-decode.h"
#include "upload.h"

#include "reader-native.h"
#include "services.h"
#include "wire.h"
#include "numeric_text.h"

#include <math.h>
#include <pthread.h>
#ifdef __ANDROID__
#include "android_sink.h"
#include "android.h"
#include <aaudio/AAudio.h>
#include <dlfcn.h>
#elif defined(_WIN32)
#include "windows_sink.h"
#include <windows.h>
#include <mmsystem.h>
#else
#include <pulse/error.h>
#include <pulse/simple.h>
#endif
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#ifndef __ANDROID__
#include "virtual-input.h"
#endif

#include "opus-provider.h"

#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif
#define BLOCK_FRAMES 480
#define CACHE_BYTES ((size_t)256 << 20)
#define MAX_EFFECT_DELAY 4800 /* one hundred milliseconds at the mixing rate */
#define RECORD_BLOCK 480
#define RECORD_DEVICE "default"

/* Distance models, in LÖVE's enumeration order; the default is clamped
   inverse, matching OpenAL's initial AL_DISTANCE_MODEL. */
enum {
  DISTANCE_NONE,
  DISTANCE_INVERSE,
  DISTANCE_INVERSE_CLAMPED,
  DISTANCE_LINEAR,
  DISTANCE_LINEAR_CLAMPED,
  DISTANCE_EXPONENT,
  DISTANCE_EXPONENT_CLAMPED
};

static const char *const distance_names[] = {
    "none",          "inverse",  "inverseclamped", "linear",
    "linearclamped", "exponent", "exponentclamped"};

enum {
  EFFECT_CHORUS,
  EFFECT_COMPRESSOR,
  EFFECT_DISTORTION,
  EFFECT_ECHO,
  EFFECT_EQUALIZER,
  EFFECT_FLANGER,
  EFFECT_REVERB,
  EFFECT_RINGMOD
};

static const char *const effect_type_names[] = {"chorus", "compressor",   "distortion",
                                                "echo",   "equalizer",    "flanger",
                                                "reverb", "ringmodulator"};

enum { WAVE_SINE, WAVE_TRIANGLE, WAVE_SAWTOOTH, WAVE_SQUARE };

static const char *const waveform_names[] = {"sine", "triangle", "sawtooth", "square"};

/* The scene and per-source effect limits match the browser service so both
   backends report the same capability, in line with typical EFX hardware. */
enum {
  MAX_SCENE_EFFECTS = 64,
  MAX_SOURCE_EFFECTS = 1,
  MAX_QUEUED_PARTS = 64,
  STREAM_BUFFERS = 4
};

/* Direct filter types with their two LÖVE gain parameters. */
enum { FILTER_NONE, FILTER_LOWPASS, FILTER_HIGHPASS, FILTER_BANDPASS };

static const char *const filter_type_names[] = {"lowpass", "highpass", "bandpass"};

/* One tunable effect parameter: name, result slot, kind (float, waveform
   name or boolean) and the EFX range with its default. */
typedef struct {
  const char *name;
  unsigned char slot, kind; /* 0 float, 1 waveform, 2 boolean */
  float min, initial, max;
} EffectParam;

enum {
  P_VOLUME, /* every effect's shared volume */
  P_A,
  P_B,
  P_C,
  P_D,
  P_E,
  P_F,
  P_G,
  P_H,
  P_I,
  P_J
};

#define FLOAT_PARAM(key, slot, low, start, high) {key, slot, 0, low, start, high}
#define WAVE_PARAM(key, slot) {key, slot, 1, WAVE_SINE, WAVE_SINE, WAVE_SQUARE}
#define BOOL_PARAM(key, slot) {key, slot, 2, 0, 1, 1}

static const EffectParam chorus_params[] = {WAVE_PARAM("waveform", P_A),
                                            FLOAT_PARAM("phase", P_B, -180, 90, 180),
                                            FLOAT_PARAM("rate", P_C, 0, 0.3, 10),
                                            FLOAT_PARAM("depth", P_D, 0, 0.1, 1),
                                            FLOAT_PARAM("feedback", P_E, -1, 0.2, 1),
                                            FLOAT_PARAM("delay", P_F, 0, 0.004, 0.016)};

static const EffectParam flanger_params[] = {
    WAVE_PARAM("waveform", P_A),
    FLOAT_PARAM("phase", P_B, -180, 0, 180),
    FLOAT_PARAM("rate", P_C, 0, 0.27, 10),
    FLOAT_PARAM("depth", P_D, 0, 1, 1),
    FLOAT_PARAM("feedback", P_E, -1, -0.5, 1),
    FLOAT_PARAM("delay", P_F, 0, 0.001, 0.004)};

static const EffectParam reverb_params[] = {
    FLOAT_PARAM("gain", P_A, 0, 0.32, 1),
    FLOAT_PARAM("highgain", P_B, 0, 0.89, 1),
    FLOAT_PARAM("density", P_C, 0, 1, 1),
    FLOAT_PARAM("diffusion", P_D, 0, 1, 1),
    FLOAT_PARAM("decaytime", P_E, 0.1, 1.49, 20),
    FLOAT_PARAM("decayhighratio", P_F, 0.1, 0.83, 2),
    FLOAT_PARAM("earlygain", P_G, 0, 0.7, 3),
    FLOAT_PARAM("earlydelay", P_H, 0, 0.007, 0.1),
    FLOAT_PARAM("lategain", P_I, 0, 1.26, 10),
    FLOAT_PARAM("latedelay", P_J, 0, 0.011, 0.1)};

static const EffectParam distortion_params[] = {
    FLOAT_PARAM("gain", P_A, 0.01, 0.05, 1), FLOAT_PARAM("edge", P_B, 0, 0.2, 1),
    FLOAT_PARAM("lowcut", P_C, 16, 8000, 16000),
    FLOAT_PARAM("center", P_D, 80, 3600, 16000),
    FLOAT_PARAM("bandwidth", P_E, 80, 3600, 16000)};

static const EffectParam echo_params[] = {
    FLOAT_PARAM("delay", P_A, 0, 0.1, 0.1), FLOAT_PARAM("tapdelay", P_B, 0, 0.1, 0.1),
    FLOAT_PARAM("damping", P_C, 0, 0.1, 0.99), FLOAT_PARAM("feedback", P_D, 0, 0.5, 1),
    FLOAT_PARAM("spread", P_E, -1, -1, 1)};

static const EffectParam ringmod_params[] = {
    WAVE_PARAM("waveform", P_A), FLOAT_PARAM("frequency", P_B, 0, 440, 8000),
    FLOAT_PARAM("highcut", P_C, 0, 8000, 24000)};

static const EffectParam compressor_params[] = {BOOL_PARAM("enable", P_A)};

static const EffectParam equalizer_params[] = {
    FLOAT_PARAM("lowgain", P_A, 0.126, 1, 3.98),
    FLOAT_PARAM("lowcut", P_B, 40, 200, 600),
    FLOAT_PARAM("lowmidgain", P_C, 0.126, 1, 3.98),
    FLOAT_PARAM("lowmidfrequency", P_D, 80, 500, 2400),
    FLOAT_PARAM("lowmidbandwidth", P_E, 0.01, 1, 1),
    FLOAT_PARAM("highmidgain", P_F, 0.126, 1, 3.98),
    FLOAT_PARAM("highmidfrequency", P_G, 500, 1800, 12500),
    FLOAT_PARAM("highmidbandwidth", P_H, 0.01, 1, 1),
    FLOAT_PARAM("highgain", P_I, 0.126, 1, 3.98),
    FLOAT_PARAM("highcut", P_J, 4000, 5000, 16000)};

static const struct {
  const char *name;
  const EffectParam *params;
  size_t count;
} effect_specs[] = {
    {"chorus", chorus_params, sizeof chorus_params / sizeof *chorus_params},
    {"compressor", compressor_params,
     sizeof compressor_params / sizeof *compressor_params},
    {"distortion", distortion_params,
     sizeof distortion_params / sizeof *distortion_params},
    {"echo", echo_params, sizeof echo_params / sizeof *echo_params},
    {"equalizer", equalizer_params, sizeof equalizer_params / sizeof *equalizer_params},
    {"flanger", flanger_params, sizeof flanger_params / sizeof *flanger_params},
    {"reverb", reverb_params, sizeof reverb_params / sizeof *reverb_params},
    {"ringmodulator", ringmod_params, sizeof ringmod_params / sizeof *ringmod_params}};

typedef struct Sound {
  uint32_t resource;
  AudioPcm pcm;
  FilesReader *reader;
  size_t stream_frames;
  int users;
  int loaded, mutable_pcm;
  unsigned last_used;
  struct Sound *next;
} Sound;

/* A part of a voice: FRAMES frames of SOUND from FIRST, or silence. */
typedef struct {
  Sound *sound;
  size_t first, frames;
} Part;

/* An RBJ biquad section with its own per-channel state. */
typedef struct {
  double b0, b1, b2, a1, a2, x1, x2, y1, y2;
} Biquad;

typedef struct {
  int type;
  double low, high;
  Biquad channels[2];
} VoiceFilter;

typedef struct Voice {
  int id;
  Part *parts;
  size_t part_count, part;
  double position; /* frames into the current part, at the mixing rate */
  double base;     /* frames of earlier parts, for tell() */
  AudioStream *decoder;
  size_t stream_start, stream_count;
  float decoded[(BLOCK_FRAMES + 1) * 2];
  float volume;
  double rate, left_gain, right_gain;
  int loop, paused, queue, mono;
  /* Spatial state in the units LÖVE uses. */
  double pos[3], vel[3], dir[3];
  double cone_inner, cone_outer; /* degrees */
  double cone_outer_gain, cone_outer_high;
  double rolloff, ref_dist, max_dist, air;
  double min_volume, max_volume;
  int relative;
  /* Direct filter and effect send. */
  VoiceFilter direct, wet;
  double filter_volume;
  double air_state[2];
  char send[32];
  double send_volume;
  struct Voice *next;
} Voice;

/* An effect bus: voices send into INPUT and the processed output joins the
   master mix. State covers every effect kind; each uses what it needs. */
typedef struct EffectBus {
  struct EffectBus *next;
  char name[32];
  int type;
  float p[12];
  float *input; /* BLOCK_FRAMES * AUDIO_CHANNELS of send accumulation */
  int active;
  float delay[2][MAX_EFFECT_DELAY];
  size_t cursor;
  float damp_state[2];
  float early_damp[2];
  float comb_line[2][4][1250], comb_damp[2][4];
  float allpass_line[2][2][700];
  float early_line[2][480];
  size_t comb_pos, allpass_pos, early_pos;
  double lfo_phase[2], ring_phase, envelope;
  Biquad eq[2][4], pre[2];
} EffectBus;

/* Microphone capture; SAMPLES holds interleaved 8 or 16-bit PCM. */
typedef struct Recorder {
  pthread_mutex_t lock;
  pthread_t thread;
  void *stream; /* pa_simple where the platform provides capture */
  void *capture_library;
  unsigned char *samples;
  size_t bytes, limit;
  unsigned rate, bits, channels;
  int recording;
} Recorder;

enum { MIX_SLOTS = 4 };

typedef struct {
  uint64_t sequence;
  struct timespec deadline;

  enum { MIX_EMPTY, MIX_PENDING, MIX_TAKEN, MIX_READY } state;

  float samples[BLOCK_FRAMES * AUDIO_CHANNELS];
} MixSlot;

typedef struct {
  ZxRuntime *runtime;
  AudioEncoder *encoders;
  double next_encoder;
#ifndef __ANDROID__
  VirtualInput *inputs;
  double next_input;
#endif
  pthread_mutex_t lock;
  int processing;
  uint64_t sequence;
  MixSlot mix[MIX_SLOTS];
  pthread_cond_t wake;
  pthread_t thread;
  int started, closing, broken;
#if defined(__ANDROID__) || defined(_WIN32)
  Sink *stream;
#else
  pa_simple *stream;
#endif
  Voice *voices;
  int next_id;
  Sound *sounds;
  size_t sound_bytes;
  unsigned tick;
  AudioUploads uploads;
  pthread_cond_t decode_wake;
  pthread_t decoder;
  int decoder_started, decoder_closing;
  EffectBus *effects;
  Recorder recorder;
#ifdef __ANDROID__
  void *microphone_permission;
#endif
  double listener_pos[3], listener_vel[3], listener_fwd[3], listener_up[3];
  double doppler, master_volume;
  int distance_model;
} Audio;

static size_t pcm_bytes(const AudioPcm *pcm) {
  return pcm->frames * AUDIO_CHANNELS * sizeof *pcm->samples;
}

static size_t sound_frames(const Sound *sound) {
  return sound->reader ? sound->stream_frames : sound->pcm.frames;
}

static double clamp(double value, double low, double high) {
  return value < low ? low : value > high ? high : value;
}

static double length3(const double *v) {
  return sqrt(v[0] * v[0] + v[1] * v[1] + v[2] * v[2]);
}

static double dot3(const double *a, const double *b) {
  return a[0] * b[0] + a[1] * b[1] + a[2] * b[2];
}

static void free_sound(Sound *sound) {
  files_reader_dispose(sound->reader);
  free(sound->pcm.samples);
  free(sound);
}

/* Removes the voice at *AT; the caller holds the lock. */
static void finish(Voice **at) {
  Voice *voice = *at;
  *at = voice->next;
  for (size_t i = 0; i < voice->part_count; i++) {
    if (voice->parts[i].sound) {
      voice->parts[i].sound->users--;
    }
  }
  audio_stream_close(voice->decoder);
  free(voice->parts);
  free(voice);
}

static void biquad_lowpass(Biquad *f, double cutoff, double q) {
  double w = 2 * M_PI * clamp(cutoff, 10, AUDIO_RATE / 2.0 - 100) / AUDIO_RATE;
  double alpha = sin(w) / (2 * q), c = cos(w), a0 = 1 + alpha;
  *f = (Biquad){.b0 = (1 - c) / 2 / a0,
                .b1 = (1 - c) / a0,
                .b2 = (1 - c) / 2 / a0,
                .a1 = -2 * c / a0,
                .a2 = (1 - alpha) / a0};
}

static void biquad_highpass(Biquad *f, double cutoff, double q) {
  double w = 2 * M_PI * clamp(cutoff, 10, AUDIO_RATE / 2.0 - 100) / AUDIO_RATE;
  double alpha = sin(w) / (2 * q), c = cos(w), a0 = 1 + alpha;
  *f = (Biquad){.b0 = (1 + c) / 2 / a0,
                .b1 = -(1 + c) / a0,
                .b2 = (1 + c) / 2 / a0,
                .a1 = -2 * c / a0,
                .a2 = (1 - alpha) / a0};
}

static void biquad_bandpass(Biquad *f, double cutoff, double q) {
  double w = 2 * M_PI * clamp(cutoff, 10, AUDIO_RATE / 2.0 - 100) / AUDIO_RATE;
  double alpha = sin(w) / (2 * q), c = cos(w), a0 = 1 + alpha;
  *f = (Biquad){.b0 = alpha / a0,
                .b1 = 0,
                .b2 = -alpha / a0,
                .a1 = -2 * c / a0,
                .a2 = (1 - alpha) / a0};
}

/* Peaking and shelving sections take linear (not decibel) gains, the units
   the EFX effect parameters and LÖVE's equalizer use. */
static void biquad_peak(Biquad *f, double cutoff, double q, double gain) {
  double amp = clamp(gain, 0.01, 16);
  double w = 2 * M_PI * clamp(cutoff, 10, AUDIO_RATE / 2.0 - 100) / AUDIO_RATE;
  double alpha = sin(w) / (2 * q), c = cos(w), a0 = 1 + alpha / amp;
  *f = (Biquad){.b0 = (1 + alpha * amp) / a0,
                .b1 = -2 * c / a0,
                .b2 = (1 - alpha * amp) / a0,
                .a1 = -2 * c / a0,
                .a2 = (1 - alpha / amp) / a0};
}

static void biquad_shelf(Biquad *f, double cutoff, double gain, int high) {
  double amp = clamp(gain, 0.01, 16);
  double w = 2 * M_PI * clamp(cutoff, 10, AUDIO_RATE / 2.0 - 100) / AUDIO_RATE;
  double c = cos(w), s = sin(w);
  double sq = 2 * sqrt(amp) * s * 0.7071067811865476;
  double a0 = (amp + 1) - (amp - 1) * c + sq;
  double b0, b1, b2, a1, a2;
  if (high) {
    b0 = amp * ((amp + 1) + (amp - 1) * c + sq);
    b1 = -2 * amp * ((amp - 1) + (amp + 1) * c);
    b2 = amp * ((amp + 1) + (amp - 1) * c - sq);
    a1 = 2 * ((amp - 1) - (amp + 1) * c);
    a2 = (amp + 1) - (amp - 1) * c - sq;
  } else {
    b0 = amp * ((amp + 1) - (amp - 1) * c + sq);
    b1 = 2 * amp * ((amp - 1) - (amp + 1) * c);
    b2 = amp * ((amp + 1) - (amp - 1) * c - sq);
    a1 = -2 * ((amp - 1) + (amp + 1) * c);
    a2 = (amp + 1) + (amp - 1) * c - sq;
  }
  *f = (Biquad){
      .b0 = b0 / a0, .b1 = b1 / a0, .b2 = b2 / a0, .a1 = a1 / a0, .a2 = a2 / a0};
}

static double biquad_step(Biquad *f, double x) {
  double y = f->b0 * x + f->b1 * f->x1 + f->b2 * f->x2 - f->a1 * f->y1 - f->a2 * f->y2;
  f->x2 = f->x1;
  f->x1 = x;
  f->y2 = f->y1;
  f->y1 = y;
  return y;
}

/* Per-block mixing coefficients for one voice. */
typedef struct {
  double left, right, send, pitch;
} VoiceMix;

/* OpenAL's distance models: gain from distance, reference distance, rolloff
   and maximum distance; clamped variants clamp the distance first. */
static double distance_gain(int model, double d, double ref, double roll, double maxd) {
  switch (model) {
  case DISTANCE_NONE:
    return 1;
  case DISTANCE_INVERSE:
    return ref / (ref + roll * (d - ref));
  case DISTANCE_INVERSE_CLAMPED: {
    double cd = clamp(d, ref, maxd);
    return ref / (ref + roll * (cd - ref));
  }
  case DISTANCE_LINEAR:
    return 1 - roll * (d - ref) / (maxd - ref);
  case DISTANCE_LINEAR_CLAMPED: {
    double cd = clamp(d, ref, maxd);
    return 1 - roll * (cd - ref) / (maxd - ref);
  }
  case DISTANCE_EXPONENT:
    return pow(d / ref, -roll);
  case DISTANCE_EXPONENT_CLAMPED:
    return pow(clamp(d, ref, maxd) / ref, -roll);
  }
  return 1;
}

/* The OpenAL doppler formula: relative listener and source motion along the
   source direction scale the playback pitch. */
static double doppler_pitch(Audio *audio, const Voice *voice, const double *to_source) {
  double speed = 343.3 * audio->doppler;
  if (speed <= 0) {
    return 1;
  }
  double vss = dot3(voice->vel, to_source), vls = dot3(audio->listener_vel, to_source);
  if (!vss && !vls) {
    return 1;
  }
  return clamp((speed - vls) / (speed + vss), 0.01, 10);
}

/* Computes gains for one block: source volume times the distance model and
   cone response, constant-power panning, the send level and the doppler
   pitch. Stereo sources skip spatial audio, like LÖVE. */
static void voice_mix(Audio *audio, Voice *voice, VoiceMix *mix) {
  double gain = 1, pan = 0;
  mix->pitch = voice->rate;
  mix->left = mix->right = 1;
  mix->send = voice->send_volume;
  if (!voice->mono) {
    gain = voice->volume;
  } else {
    double rel[3];
    for (size_t i = 0; i < 3; i++) {
      rel[i] = voice->relative ? voice->pos[i] : voice->pos[i] - audio->listener_pos[i];
    }
    double d = length3(rel);
    double to_source[3] = {0, 0, -1};
    if (d > 1e-9) {
      to_source[0] = rel[0] / d;
      to_source[1] = rel[1] / d;
      to_source[2] = rel[2] / d;
    }
    /* Panning uses the listener's right vector, forward cross up. */
    double right[3] = {audio->listener_fwd[1] * audio->listener_up[2] -
                           audio->listener_fwd[2] * audio->listener_up[1],
                       audio->listener_fwd[2] * audio->listener_up[0] -
                           audio->listener_fwd[0] * audio->listener_up[2],
                       audio->listener_fwd[0] * audio->listener_up[1] -
                           audio->listener_fwd[1] * audio->listener_up[0]};
    double right_length = length3(right);
    if (right_length > 1e-9) {
      for (size_t i = 0; i < 3; i++) {
        right[i] /= right_length;
      }
      pan = clamp(dot3(rel, right) / (d > 1 ? d : 1), -1, 1);
    }
    double distance = d > 1e-9 ? d : 1e-9;
    gain =
        voice->volume * distance_gain(audio->distance_model, distance, voice->ref_dist,
                                      voice->rolloff, voice->max_dist);
    /* Cone response from the source direction towards the listener. */
    double dir_length = length3(voice->dir);
    if (dir_length > 1e-9 && voice->cone_inner < 360) {
      double cos_angle = 0;
      for (size_t i = 0; i < 3; i++) {
        cos_angle += voice->dir[i] / dir_length * -to_source[i];
      }
      double angle = acos(clamp(cos_angle, -1, 1)) * 180 / M_PI;
      double inner = voice->cone_inner * .5, outer = voice->cone_outer * .5;
      double cone = angle <= inner   ? 1
                    : angle >= outer ? voice->cone_outer_gain
                                     : 1 + (voice->cone_outer_gain - 1) *
                                               (angle - inner) / (outer - inner);
      gain *= cone;
    }
    mix->pitch *= doppler_pitch(audio, voice, to_source);
    double theta = (pan + 1) * M_PI / 4;
    mix->left = cos(theta);
    mix->right = sin(theta);
  }
  mix->left *= clamp(gain, voice->min_volume, voice->max_volume);
  mix->right *= clamp(gain, voice->min_volume, voice->max_volume);
  mix->left *= voice->left_gain;
  mix->right *= voice->right_gain;

  if (!(mix->pitch > 0)) {
    mix->pitch = 1e-6;
  }
}

/* Renders BLOCK_FRAMES output frames of one voice into the master mix and
   its effect send, with pitch resampling, the direct filter and air
   absorption. Returns nonzero when the voice finished. */
static int mix_voice(Audio *audio, Voice *voice, float *block) {
  VoiceMix mix;
  voice_mix(audio, voice, &mix);
  EffectBus *bus = NULL;
  if (voice->send[0]) {
    for (EffectBus *at = audio->effects; at; at = at->next) {
      if (!strcmp(at->name, voice->send)) {
        bus = at;
        break;
      }
    }
    if (!bus) {
      voice->send[0] = 0;
    }
  }
  int filtered = voice->direct.type != FILTER_NONE;
  /* Air absorption: a lowpass whose cutoff falls with travelled distance. */
  double air_cutoff = 0;
  if (voice->air > 0 && voice->mono) {
    double d = length3(voice->pos);
    air_cutoff = 20000 / (1 + voice->air * d * 0.02);
    if (air_cutoff >= AUDIO_RATE / 2.0 - 100) {
      air_cutoff = 0;
    }
  }
  double air_coef = air_cutoff ? 1 - exp(-2 * M_PI * air_cutoff / AUDIO_RATE) : 0;
  size_t done = 0;
  while (done < BLOCK_FRAMES) {
    if (voice->part >= voice->part_count) {
      return voice->queue ? 0 : 1;
    }
    Part *part = &voice->parts[voice->part];
    if (voice->position >= (double)part->frames) {
      voice->base += part->frames;
      voice->position -= part->frames;
      voice->part++;
      if (voice->part == voice->part_count) {
        voice->part = 0;
        if (!voice->loop) {
          if (voice->queue) {
            voice->part = voice->part_count; /* drained: wait for more */
            return 0;
          }
          return 1;
        }
        voice->base = 0;
      }
      if (voice->decoder) {
        audio_stream_close(voice->decoder);
        voice->decoder = NULL;
        voice->stream_count = 0;
      }
      continue;
    }
    if (part->sound && !part->sound->reader && !filtered && !air_coef && !bus &&
        mix.pitch == 1 && voice->position == floor(voice->position)) {
      size_t pos = (size_t)voice->position, n = part->frames - pos;
      if (n > BLOCK_FRAMES - done) {
        n = BLOCK_FRAMES - done;
      }
      zx_mix_stereo(block + done * 2,
                    part->sound->pcm.samples + (part->first + pos) * 2, n, mix.left,
                    mix.right);
      done += n;
      voice->position += n;
      continue;
    }
    double left = 0, right = 0;
    if (part->sound && part->frames) {
      if (part->sound->reader) {
        if (!voice->decoder) {
          voice->decoder = audio_stream_open(part->sound->reader);
          size_t offset = (size_t)part->first + (size_t)voice->position;
          if (!voice->decoder ||
              (offset && !audio_stream_seek(voice->decoder, offset))) {
            return 1;
          }
        }
        size_t frame = part->first + (size_t)voice->position;
        if (!voice->stream_count || frame < voice->stream_start ||
            frame >= voice->stream_start + voice->stream_count) {
          if (voice->stream_count &&
              frame != voice->stream_start + voice->stream_count &&
              !audio_stream_seek(voice->decoder, frame)) {
            return 1;
          }
          voice->stream_start = frame;
          voice->stream_count =
              audio_stream_read(voice->decoder, voice->decoded, BLOCK_FRAMES);
          if (audio_stream_failed(voice->decoder)) {
            return 1;
          }
          if (!voice->stream_count) {
            voice->position = part->frames;
            continue;
          }
        }
        size_t k = frame - voice->stream_start;
        const float *v = voice->decoded + 2 * k;
        double frac =
            k + 1 < voice->stream_count ? voice->position - floor(voice->position) : 0;
        left = v[0] + (v[2] - v[0]) * frac;
        right = v[1] + (v[3] - v[1]) * frac;
      } else {
        const float *base = part->sound->pcm.samples + part->first * AUDIO_CHANNELS;
        size_t index = (size_t)voice->position;
        double frac = voice->position - index;
        const float *a = base + index * AUDIO_CHANNELS;
        size_t next = index + 1 < part->frames ? index + 1 : index;
        const float *b = base + next * AUDIO_CHANNELS;
        left = a[0] + (b[0] - a[0]) * frac;
        right = a[1] + (b[1] - a[1]) * frac;
      }
    }
    voice->position += mix.pitch;
    if (air_coef) {
      voice->air_state[0] += air_coef * (left - voice->air_state[0]);
      voice->air_state[1] += air_coef * (right - voice->air_state[1]);
      left = voice->air_state[0];
      right = voice->air_state[1];
    }
    left *= mix.left;
    right *= mix.right;
    size_t at = done * AUDIO_CHANNELS;
    if (bus) {
      double l = left, r = right;
      if (voice->wet.type) {
        l = biquad_step(&voice->wet.channels[0], l);
        r = biquad_step(&voice->wet.channels[1], r);
      }
      bus->input[at] += (float)(l * mix.send);
      bus->input[at + 1] += (float)(r * mix.send);
      bus->active = 1;
    }
    if (filtered) {
      left = biquad_step(&voice->direct.channels[0], left) * voice->filter_volume;
      right = biquad_step(&voice->direct.channels[1], right) * voice->filter_volume;
    }
    block[at] += (float)left;
    block[at + 1] += (float)right;
    done++;
  }
  return 0;
}

static double lfo_value(int waveform, double phase) {
  double t = phase - floor(phase);
  switch (waveform) {
  case WAVE_SINE:
    return sin(2 * M_PI * t);
  case WAVE_TRIANGLE:
    return t < 0.5 ? 4 * t - 1 : 3 - 4 * t;
  case WAVE_SAWTOOTH:
    return 2 * t - 1;
  default:
    return t < 0.5 ? 1 : -1;
  }
}

/* Processes one effect bus block of accumulated send audio in place. */
static void process_bus(EffectBus *bus) {
  float *input = bus->input;
  float volume = bus->p[P_VOLUME];
  double rate_seconds = 1.0 / AUDIO_RATE;
  if (bus->type == EFFECT_RINGMOD) {
    double cutoff = bus->p[P_C],
           coef = cutoff ? 1 - exp(-2 * M_PI * cutoff * rate_seconds) : 1;
    double phase_step = bus->p[P_B] * rate_seconds;
    for (size_t i = 0; i < BLOCK_FRAMES; i++) {
      double l = input[i * 2], r = input[i * 2 + 1];
      if (cutoff) {
        bus->damp_state[0] += coef * (l - bus->damp_state[0]);
        bus->damp_state[1] += coef * (r - bus->damp_state[1]);
        l = bus->damp_state[0];
        r = bus->damp_state[1];
      }
      double wave = lfo_value((int)bus->p[P_A], bus->ring_phase);
      input[i * 2] = (float)(l * wave);
      input[i * 2 + 1] = (float)(r * wave);
      bus->ring_phase += phase_step;
    }
  } else if (bus->type == EFFECT_COMPRESSOR) {
    if (bus->p[P_A] > 0.5) {
      for (size_t i = 0; i < BLOCK_FRAMES; i++) {
        double level = fmax(fabs(input[i * 2]), fabs(input[i * 2 + 1]));
        bus->envelope = fmax(bus->envelope * 0.9995, level);
        double scale = 1;
        if (bus->envelope > 0.7) {
          scale = pow(0.7 / bus->envelope, 0.6);
        }
        input[i * 2] = (float)(input[i * 2] * scale);
        input[i * 2 + 1] = (float)(input[i * 2 + 1] * scale);
      }
    }
  } else if (bus->type == EFFECT_DISTORTION) {
    double drive = 1 + bus->p[P_B] * 15;
    double normal = tanh(drive);
    for (int c = 0; c < 2; c++) {
      biquad_highpass(&bus->pre[c], bus->p[P_C], 0.7071);
    }
    for (size_t i = 0; i < BLOCK_FRAMES; i++) {
      for (int c = 0; c < 2; c++) {
        double shaped =
            tanh(biquad_step(&bus->pre[c], input[i * 2 + c]) * drive) / normal;
        input[i * 2 + c] = (float)(shaped * bus->p[P_A] * 4);
      }
    }
    /* A mild presence band keeps the centre response audible. */
    for (int c = 0; c < 2; c++) {
      biquad_peak(&bus->eq[c][0], bus->p[P_D],
                  bus->p[P_D] / clamp(bus->p[P_E], 1, bus->p[P_D]), 1);
    }
    for (size_t i = 0; i < BLOCK_FRAMES; i++) {
      for (int c = 0; c < 2; c++) {
        input[i * 2 + c] = (float)biquad_step(&bus->eq[c][0], input[i * 2 + c]);
      }
    }
  } else if (bus->type == EFFECT_ECHO || bus->type == EFFECT_CHORUS ||
             bus->type == EFFECT_FLANGER || bus->type == EFFECT_REVERB) {
    /* Delay-line effects share the per-channel delay buffers. */
    for (size_t i = 0; i < BLOCK_FRAMES; i++) {
      for (int c = 0; c < 2; c++) {
        size_t position = bus->cursor;
        double out = 0;
        if (bus->type == EFFECT_ECHO) {
          double tap = bus->p[c ? P_B : P_A] * AUDIO_RATE;
          size_t at =
              position + MAX_EFFECT_DELAY - (size_t)clamp(tap, 1, MAX_EFFECT_DELAY);
          double delayed = bus->delay[c][at % MAX_EFFECT_DELAY];
          bus->damp_state[c] += (1 - bus->p[P_C]) * (delayed - bus->damp_state[c]);
          out = bus->damp_state[c];
          bus->delay[c][position] = input[i * 2 + c] + (float)(out * bus->p[P_D]);
        } else if (bus->type == EFFECT_REVERB) {
          static const size_t comb_len[4] = {1120, 1180, 1240, 1250};
          static const size_t allpass_len[2] = {548, 620};
          double wet[2] = {0, 0};
          for (int c = 0; c < 2; c++) {
            double dry = input[i * 2 + c];
            for (size_t k = 0; k < 4; k++) {
              size_t len = comb_len[k] + (c ? 23 : 0);
              size_t at = (bus->comb_pos + 1250 - len) % 1250;
              double output = bus->comb_line[c][k][at];
              bus->comb_damp[c][k] +=
                  (1 - bus->p[P_B] * 0.6) * (output - bus->comb_damp[c][k]);
              double decay = pow(10, -3 * len / (double)AUDIO_RATE / bus->p[P_E]);
              bus->comb_line[c][k][bus->comb_pos % 1250] =
                  (float)(dry + bus->comb_damp[c][k] * decay);
              wet[c] += output;
            }
            double value = wet[c] / 4;
            for (size_t k = 0; k < 2; k++) {
              size_t len = allpass_len[k] + (c ? 19 : 0);
              size_t at = (bus->allpass_pos + 700 - len) % 700;
              double buffered = bus->allpass_line[c][k][at];
              double coefficient = -0.5 * clamp(bus->p[P_D], 0, 1);
              double output = value + buffered * coefficient;
              bus->allpass_line[c][k][bus->allpass_pos % 700] =
                  (float)(value - output * coefficient);
              value = output;
            }
            /* Early reflection: a short damped delay ahead of the tail. */
            size_t early = (size_t)clamp(bus->p[P_H] * AUDIO_RATE, 1, 470);
            size_t at = (bus->early_pos + 480 - early) % 480;
            bus->early_damp[c] += 0.6 * (bus->early_line[c][at] - bus->early_damp[c]);
            bus->early_line[c][bus->early_pos % 480] = (float)dry;
            input[i * 2 + c] =
                (float)(value * bus->p[P_I] + bus->early_damp[c] * bus->p[P_G]);
          }
        } else {
          /* Chorus and flanger: a modulated tap through the delay line. */
          double depth = bus->p[P_D] * bus->p[P_F] * AUDIO_RATE;
          double lfo = lfo_value((int)bus->p[P_A], bus->lfo_phase[c]);
          double tap = bus->p[P_F] * AUDIO_RATE + lfo * depth * 0.5;
          size_t at =
              position + MAX_EFFECT_DELAY - (size_t)clamp(tap, 1, MAX_EFFECT_DELAY - 1);
          out = bus->delay[c][at % MAX_EFFECT_DELAY];
          bus->delay[c][position] = input[i * 2 + c] + (float)(out * bus->p[P_E]);
          bus->lfo_phase[c] +=
              bus->p[P_C] * rate_seconds * (c ? 1.0 + bus->p[P_B] / 360 : 1.0);
        }
        input[i * 2 + c] = (float)(out * volume);
      }
      bus->cursor = (bus->cursor + 1) % MAX_EFFECT_DELAY;
      if (bus->type == EFFECT_REVERB) {
        bus->comb_pos = (bus->comb_pos + 1) % 1250;
        bus->allpass_pos = (bus->allpass_pos + 1) % 700;
        bus->early_pos = (bus->early_pos + 1) % 480;
      }
    }
  } else if (bus->type == EFFECT_EQUALIZER) {
    for (int c = 0; c < 2; c++) {
      biquad_shelf(&bus->eq[c][0], bus->p[P_B], bus->p[P_A], 0);
      biquad_peak(&bus->eq[c][1], bus->p[P_D],
                  clamp(bus->p[P_D] / 2 / clamp(bus->p[P_E], 0.01, 1), 0.1, 18),
                  bus->p[P_C]);
      biquad_peak(&bus->eq[c][2], bus->p[P_G],
                  clamp(bus->p[P_G] / 2 / clamp(bus->p[P_H], 0.01, 1), 0.1, 18),
                  bus->p[P_F]);
      biquad_shelf(&bus->eq[c][3], bus->p[P_J], bus->p[P_I], 1);
    }
    for (size_t i = 0; i < BLOCK_FRAMES; i++) {
      for (int c = 0; c < 2; c++) {
        double value = input[i * 2 + c];
        for (size_t k = 0; k < 4; k++) {
          value = biquad_step(&bus->eq[c][k], value);
        }
        input[i * 2 + c] = (float)(value * volume);
      }
    }
  }
}

static int outstanding(const MixSlot *slot) {
  return slot->state == MIX_PENDING || slot->state == MIX_TAKEN;
}

/* A sink can request several blocks at once when filling its own buffer.
 * Give each request four block periods, even during a burst. Never overwrite
 * outstanding input. Real time is the clock used by the condition variable. */
static void check_mix_deadlines(Audio *audio) {
  struct timespec now;
  clock_gettime(CLOCK_REALTIME, &now);
  for (int i = 0; i < MIX_SLOTS; i++) {
    MixSlot *slot = &audio->mix[i];
    if (outstanding(slot) && (now.tv_sec > slot->deadline.tv_sec ||
                              (now.tv_sec == slot->deadline.tv_sec &&
                               now.tv_nsec >= slot->deadline.tv_nsec))) {
      audio->broken = 1;
    }
  }
}

static void process_mix(Audio *audio, float *block) {
  MixSlot *slot = &audio->mix[audio->sequence % MIX_SLOTS];
  for (size_t i = 0; i < BLOCK_FRAMES * AUDIO_CHANNELS; i++) {
    float input = block[i];
    block[i] = slot->state == MIX_READY ? slot->samples[i] : 0;
    slot->samples[i] = input;
  }
  clock_gettime(CLOCK_REALTIME, &slot->deadline);
  slot->deadline.tv_nsec += 1000000000LL * MIX_SLOTS * BLOCK_FRAMES / AUDIO_RATE;
  if (slot->deadline.tv_nsec >= 1000000000) {
    slot->deadline.tv_sec++;
    slot->deadline.tv_nsec -= 1000000000;
  }
  slot->sequence = ++audio->sequence;
  slot->state = MIX_PENDING;
}

static void clear_mix(Audio *audio) {
  audio->processing = 0;
  memset(audio->mix, 0, sizeof audio->mix);
  pthread_cond_signal(&audio->wake);
}

static void mix_block(Audio *audio, float *block) {
  memset(block, 0, BLOCK_FRAMES * AUDIO_CHANNELS * sizeof *block);
  for (EffectBus *bus = audio->effects; bus; bus = bus->next) {
    bus->active = 0;
    memset(bus->input, 0, BLOCK_FRAMES * AUDIO_CHANNELS * sizeof *bus->input);
  }
  for (Voice **at = &audio->voices; *at;) {
    Voice *voice = *at;
    if (voice->paused) {
      at = &voice->next;
      continue;
    }
    if (mix_voice(audio, voice, block)) {
      finish(at);
    } else {
      at = &voice->next;
    }
  }
  for (EffectBus *bus = audio->effects; bus; bus = bus->next) {
    if (bus->active) {
      process_bus(bus);
      for (size_t i = 0; i < BLOCK_FRAMES * AUDIO_CHANNELS; i++) {
        block[i] += bus->input[i];
      }
    }
  }
  if (audio->processing) {
    process_mix(audio, block);
  }
  for (size_t i = 0; i < BLOCK_FRAMES * AUDIO_CHANNELS; i++) {
    block[i] *= audio->master_volume;
    block[i] = block[i] > 1 ? 1 : block[i] < -1 ? -1 : block[i];
  }
}

/* Retained paused voices and drained streaming queues are resumable state,
   not work. Explicit sample processing still needs its normal cadence. */
static int audio_work_pending(const Audio *audio) {
  if (audio->processing) {
    return 1;
  }
  for (const Voice *voice = audio->voices; voice; voice = voice->next) {
    if (!voice->paused && !(voice->queue && voice->part >= voice->part_count)) {
      return 1;
    }
  }
  return 0;
}

static void *mixer(void *state) {
  Audio *audio = state;
  float block[BLOCK_FRAMES * AUDIO_CHANNELS];
#if !defined(__ANDROID__) && !defined(_WIN32)
  /* The sound server connect can wait for hundreds of milliseconds, so it
   * never runs on the thread that asked for sound. A failure marks the
   * output broken and drops the voices queued before it opened. */
  static const pa_sample_spec format = {
      .format = PA_SAMPLE_FLOAT32LE, .rate = AUDIO_RATE, .channels = AUDIO_CHANNELS};
  /* Keep three mixer blocks queued. This leaves two blocks of scheduling
     headroom while reducing input-to-sound latency and the final drain. */
  uint32_t latency = 3 * BLOCK_FRAMES * AUDIO_CHANNELS * sizeof(float);
  pa_buffer_attr buffer = {.maxlength = (uint32_t)-1,
                           .tlength = latency,
                           .prebuf = (uint32_t)-1,
                           .minreq = (uint32_t)-1,
                           .fragsize = (uint32_t)-1};
  int error = 0;
  pa_simple *stream = pa_simple_new(NULL, NULL, PA_STREAM_PLAYBACK, NULL, "sound",
                                    &format, NULL, &buffer, &error);
  pthread_mutex_lock(&audio->lock);
  audio->stream = stream;
  if (!audio->stream) {
    fprintf(stderr, "audio: cannot open sound output: %s\n", pa_strerror(error));
    audio->broken = 1;
    while (audio->voices) {
      finish(&audio->voices);
    }
    pthread_mutex_unlock(&audio->lock);
    return NULL;
  }
  pthread_mutex_unlock(&audio->lock);
#endif
  for (;;) {
    pthread_mutex_lock(&audio->lock);
    while (!audio_work_pending(audio) && !audio->closing && !audio->broken) {
#ifdef __ANDROID__
      if (!sink_park(audio->stream)) {
        struct timespec until;
        clock_gettime(CLOCK_REALTIME, &until);
        until.tv_nsec += 10000000;
        if (until.tv_nsec >= 1000000000) {
          until.tv_sec++;
          until.tv_nsec -= 1000000000;
        }
        pthread_cond_timedwait(&audio->wake, &audio->lock, &until);
        continue;
      }
#endif
      pthread_cond_wait(&audio->wake, &audio->lock);
    }
    if (audio->processing) {
      const MixSlot *next = &audio->mix[audio->sequence % MIX_SLOTS];
      while (outstanding(next) && !audio->broken && !audio->closing) {
        struct timespec deadline = next->deadline;
        if (pthread_cond_timedwait(&audio->wake, &audio->lock, &deadline) &&
            outstanding(next)) {
          audio->broken = 1;
        }
      }
    }
    if (audio->closing || audio->broken) {
      pthread_mutex_unlock(&audio->lock);
      return NULL;
    }
    mix_block(audio, block);
    pthread_mutex_unlock(&audio->lock);

#if defined(__ANDROID__) || defined(_WIN32)
    if (!sink_write(audio->stream, block, sizeof block / sizeof *block)) {
      fprintf(stderr, "audio: sound output failed\n");
#else
    int error = 0;
    if (pa_simple_write(audio->stream, block, sizeof block, &error) < 0) {
      fprintf(stderr, "audio: sound output failed: %s\n", pa_strerror(error));
#endif
      pthread_mutex_lock(&audio->lock);
      audio->broken = 1;
      while (audio->voices) {
        finish(&audio->voices);
      }
      pthread_mutex_unlock(&audio->lock);
      return NULL;
    }
  }
}

/* Opens the output on first use; the caller holds the lock. The mixer opens
 * the sound server stream itself, so a UI thread never waits on that connect. */
static int start(Audio *audio) {
  if (audio->started) {
    return !audio->broken;
  }
#if defined(__ANDROID__) || defined(_WIN32)
  const char *problem = NULL;
  audio->started = 1;
  if (!sink_open(&audio->stream, &problem)) {
    fprintf(stderr, "audio: cannot open sound output%s%s\n", problem ? ": " : "",
            problem ? problem : "");
    audio->broken = 1;
    return 0;
  }
  if (pthread_create(&audio->thread, NULL, mixer, audio)) {
    sink_close(audio->stream);
    audio->stream = NULL;
    audio->broken = 1;
    return 0;
  }
#else
  audio->started = 1;
  if (pthread_create(&audio->thread, NULL, mixer, audio)) {
    audio->started = 0;
    audio->broken = 1;
    return 0;
  }
#endif
  return 1;
}

/* The request thread holds the state lock. Join outside it so the mixer can
 * finish its current write and observe closing before releasing the sink. */
static void close_output(Audio *audio) {
  clear_mix(audio);
  audio->closing = 1;
  pthread_cond_signal(&audio->wake);
  pthread_mutex_unlock(&audio->lock);
  /* The mixer may still be opening the sound server stream, so join whenever
   * the thread exists, then release whatever stream it opened. */
  if (audio->started) {
    pthread_join(audio->thread, NULL);
  }
  if (audio->stream) {
#if defined(__ANDROID__) || defined(_WIN32)
    sink_close(audio->stream);
#else
    pa_simple_flush(audio->stream, NULL);
    pa_simple_free(audio->stream);
#endif
  }
  pthread_mutex_lock(&audio->lock);
  audio->stream = NULL;
  audio->started = audio->closing = audio->broken = 0;
  while (audio->voices) {
    finish(&audio->voices);
  }
}

#if !defined(__ANDROID__) && !defined(_WIN32)

/* Preallocate the capture buffer once. Never allocate or convert samples
   in the capture thread. The server delivers exactly the requested layout. */
static void *capture(void *state) {
  Recorder *recorder = state;
  uint8_t block[RECORD_BLOCK * 4];
  size_t bytes = RECORD_BLOCK * recorder->channels * (recorder->bits / 8);
  for (;;) {
    int error;
    int failed = pa_simple_read(recorder->stream, block, bytes, &error) < 0;
    pthread_mutex_lock(&recorder->lock);
    if (failed) {
      recorder->recording = 0;
    }
    int active = recorder->recording;
    if (active) {
      size_t length = recorder->limit - recorder->bytes;
      if (length > bytes) {
        length = bytes;
      }
      memcpy(recorder->samples + recorder->bytes, block, length);
      recorder->bytes += length;
    }
    pthread_mutex_unlock(&recorder->lock);
    if (!active) {
      return NULL;
    }
  }
}

static void record_stop(Audio *audio) {
  Recorder *recorder = &audio->recorder;
  if (!recorder->stream) {
    return;
  }
  pthread_mutex_lock(&recorder->lock);
  recorder->recording = 0;
  pthread_mutex_unlock(&recorder->lock);
  pthread_join(recorder->thread, NULL);
  pa_simple_free(recorder->stream);
  recorder->stream = NULL;
}

static int record_start(Audio *audio, unsigned rate, unsigned bits, unsigned channels,
                        size_t frames) {
  Recorder *recorder = &audio->recorder;
  record_stop(audio);
  recorder->bytes = 0;
  size_t limit = frames * channels * (bits / 8);
  uint8_t *samples = realloc(recorder->samples, limit);
  if (!samples) {
    return 0;
  }
  recorder->samples = samples;
  recorder->limit = limit;
  pa_sample_spec spec = {.format = bits == 8 ? PA_SAMPLE_U8 : PA_SAMPLE_S16LE,
                         .rate = rate,
                         .channels = channels};
  pa_buffer_attr buffer = {.maxlength = UINT32_MAX,
                           .fragsize = RECORD_BLOCK * channels * (bits / 8)};
  int error;
  recorder->stream = pa_simple_new(NULL, "Ziran", PA_STREAM_RECORD, NULL, "record",
                                   &spec, NULL, &buffer, &error);
  if (!recorder->stream) {
    return 0;
  }
  recorder->rate = rate;
  recorder->bits = bits;
  recorder->channels = channels;
  recorder->recording = 1;
  if (pthread_create(&recorder->thread, NULL, capture, recorder)) {
    recorder->recording = 0;
    pa_simple_free(recorder->stream);
    recorder->stream = NULL;
    return 0;
  }
  return 1;
}

#elif defined(__ANDROID__)

static aaudio_data_callback_result_t capture_android(AAudioStream *stream, void *state,
                                                     void *data, int32_t frames) {
  (void)stream;
  Recorder *rec = state;
  pthread_mutex_lock(&rec->lock);
  size_t bytes = (size_t)frames * rec->channels * 2;
  if (bytes > rec->limit - rec->bytes) {
    bytes = rec->limit - rec->bytes;
  }
  if (rec->recording) {
    memcpy(rec->samples + rec->bytes, data, bytes);
    rec->bytes += bytes;
  }
  int active = rec->recording && rec->bytes < rec->limit;
  if (!active) {
    rec->recording = 0;
  }
  pthread_mutex_unlock(&rec->lock);
  return active ? AAUDIO_CALLBACK_RESULT_CONTINUE : AAUDIO_CALLBACK_RESULT_STOP;
}

static void record_stop(Audio *audio) {
  Recorder *rec = &audio->recorder;
  pthread_mutex_lock(&rec->lock);
  rec->recording = 0;
  pthread_mutex_unlock(&rec->lock);
  if (rec->stream && rec->capture_library) {
    aaudio_result_t (*stop)(AAudioStream *) =
        dlsym(rec->capture_library, "AAudioStream_requestStop");
    aaudio_result_t (*close)(AAudioStream *) =
        dlsym(rec->capture_library, "AAudioStream_close");
    if (stop) {
      stop(rec->stream);
    }
    if (close) {
      close(rec->stream);
    }
  }
  rec->stream = NULL;
  if (rec->capture_library) {
    dlclose(rec->capture_library);
  }
  rec->capture_library = NULL;
}

static int record_start(Audio *audio, unsigned rate, unsigned bits, unsigned channels,
                        size_t frames) {
  Recorder *rec = &audio->recorder;
  record_stop(audio);
  if (bits != 16) {
    return 0;
  }
  void *library = dlopen("libaaudio.so", RTLD_NOW | RTLD_LOCAL);
  if (!library) {
    return 0;
  }
  aaudio_result_t (*create)(AAudioStreamBuilder **) =
      dlsym(library, "AAudio_createStreamBuilder");
  void (*direction)(AAudioStreamBuilder *, aaudio_direction_t) =
      dlsym(library, "AAudioStreamBuilder_setDirection");
  void (*set_rate)(AAudioStreamBuilder *, int32_t) =
      dlsym(library, "AAudioStreamBuilder_setSampleRate");
  void (*set_channels)(AAudioStreamBuilder *, int32_t) =
      dlsym(library, "AAudioStreamBuilder_setChannelCount");
  void (*format)(AAudioStreamBuilder *, aaudio_format_t) =
      dlsym(library, "AAudioStreamBuilder_setFormat");
  void (*callback)(AAudioStreamBuilder *, AAudioStream_dataCallback, void *) =
      dlsym(library, "AAudioStreamBuilder_setDataCallback");
  aaudio_result_t (*open)(AAudioStreamBuilder *, AAudioStream **) =
      dlsym(library, "AAudioStreamBuilder_openStream");
  aaudio_result_t (*start_input)(AAudioStream *) =
      dlsym(library, "AAudioStream_requestStart");
  aaudio_result_t (*delete_builder)(AAudioStreamBuilder *) =
      dlsym(library, "AAudioStreamBuilder_delete");
  int32_t (*get_rate)(AAudioStream *) = dlsym(library, "AAudioStream_getSampleRate");
  int32_t (*get_channels)(AAudioStream *) =
      dlsym(library, "AAudioStream_getChannelCount");
  if (!create || !direction || !set_rate || !set_channels || !format || !callback ||
      !open || !start_input || !delete_builder || !get_rate || !get_channels) {
    dlclose(library);
    return 0;
  }
  rec->capture_library = library;
  rec->bytes = 0;
  rec->limit = frames * channels * 2;
  unsigned char *samples = realloc(rec->samples, rec->limit);
  if (!samples) {
    record_stop(audio);
    return 0;
  }
  rec->samples = samples;
  rec->rate = rate;
  rec->bits = bits;
  rec->channels = channels;
  AAudioStreamBuilder *builder = NULL;
  if (create(&builder) != AAUDIO_OK) {
    record_stop(audio);
    return 0;
  }
  direction(builder, AAUDIO_DIRECTION_INPUT);
  set_rate(builder, (int32_t)rate);
  set_channels(builder, (int32_t)channels);
  format(builder, AAUDIO_FORMAT_PCM_I16);
  callback(builder, capture_android, rec);
  AAudioStream *input = NULL;
  aaudio_result_t result = open(builder, &input);
  delete_builder(builder);
  rec->stream = input;
  if (result != AAUDIO_OK || !input || get_rate(input) != (int32_t)rate ||
      get_channels(input) != (int32_t)channels) {
    record_stop(audio);
    return 0;
  }
  rec->recording = 1;
  if (start_input(input) != AAUDIO_OK) {
    record_stop(audio);
    return 0;
  }
  return 1;
}

#else

typedef struct {
  HWAVEIN input;
  WAVEHDR header;
} WindowsCapture;

static void record_stop(Audio *audio) {
  Recorder *rec = &audio->recorder;
  WindowsCapture *capture = rec->stream;
  if (!capture) {
    return;
  }
  waveInStop(capture->input);
  waveInReset(capture->input);
  pthread_mutex_lock(&rec->lock);
  rec->bytes = capture->header.dwBytesRecorded;
  rec->recording = 0;
  pthread_mutex_unlock(&rec->lock);
  waveInUnprepareHeader(capture->input, &capture->header, sizeof capture->header);
  waveInClose(capture->input);
  free(capture);
  rec->stream = NULL;
}

static int record_start(Audio *audio, unsigned rate, unsigned bits, unsigned channels,
                        size_t frames) {
  Recorder *rec = &audio->recorder;
  record_stop(audio);
  rec->bytes = 0;
  rec->limit = frames * channels * (bits / 8);
  unsigned char *samples = realloc(rec->samples, rec->limit);
  if (!samples) {
    return 0;
  }
  rec->samples = samples;
  WindowsCapture *capture = calloc(1, sizeof *capture);
  if (!capture) {
    return 0;
  }
  WAVEFORMATEX format = {0};
  format.wFormatTag = WAVE_FORMAT_PCM;
  format.nChannels = channels;
  format.nSamplesPerSec = rate;
  format.wBitsPerSample = bits;
  format.nBlockAlign = channels * (bits / 8);
  format.nAvgBytesPerSec = rate * format.nBlockAlign;
  if (waveInOpen(&capture->input, WAVE_MAPPER, &format, 0, 0, CALLBACK_NULL) !=
      MMSYSERR_NOERROR) {
    free(capture);
    return 0;
  }
  capture->header.lpData = (LPSTR)rec->samples;
  capture->header.dwBufferLength = (DWORD)rec->limit;
  rec->stream = capture;
  rec->rate = rate;
  rec->bits = bits;
  rec->channels = channels;
  if (waveInPrepareHeader(capture->input, &capture->header, sizeof capture->header) !=
          MMSYSERR_NOERROR ||
      waveInAddBuffer(capture->input, &capture->header, sizeof capture->header) !=
          MMSYSERR_NOERROR ||
      waveInStart(capture->input) != MMSYSERR_NOERROR) {
    record_stop(audio);
    return 0;
  }
  rec->recording = 1;
  return 1;
}

#endif

static void evict(Audio *audio, size_t needed) {
  while (audio->sound_bytes + needed > CACHE_BYTES) {
    Sound **oldest = NULL;
    for (Sound **at = &audio->sounds; *at; at = &(*at)->next) {
      if (!(*at)->users && !(*at)->loaded &&
          (!oldest || (*at)->last_used < (*oldest)->last_used)) {
        oldest = at;
      }
    }
    if (!oldest) {
      return;
    }
    Sound *sound = *oldest;
    *oldest = sound->next;
    audio->sound_bytes -= pcm_bytes(&sound->pcm);
    free_sound(sound);
  }
}

/* The decoded sound for a resource; the caller holds the lock. */
static Sound *sound(Audio *audio, double index) {
  ZxProgram *program = &audio->runtime->program;
  if (!(index >= 0 && index <= UINT32_MAX && floor(index) == index)) {
    return NULL;
  }
  for (Sound *at = audio->sounds; at; at = at->next) {
    if (at->resource == (uint32_t)index) {
      at->last_used = ++audio->tick;
      return at;
    }
  }
  if (index >= program->resource_count) {
    return NULL;
  }
  const ZxResource *resource = &program->resources[(uint32_t)index];
  if (strncmp(resource->mime, "audio/", 6)) {
    return NULL;
  }
  AudioPcm pcm;
  if (!audio_decode(resource->bytes, resource->length, &pcm)) {
    return NULL;
  }
  evict(audio, pcm_bytes(&pcm));
  Sound *decoded = calloc(1, sizeof *decoded);
  if (!decoded) {
    free(pcm.samples);
    return NULL;
  }
  decoded->resource = (uint32_t)index;
  decoded->pcm = pcm;
  decoded->last_used = ++audio->tick;
  decoded->next = audio->sounds;
  audio->sounds = decoded;
  audio->sound_bytes += pcm_bytes(&pcm);
  return decoded;
}

/* Releasing a downloaded sound also stops voices using it. Static resources
   never pass through this path. IDs are never reused within a service. */
static void unload(Audio *audio, double id) {
  audio_upload_drop(audio_upload_find(&audio->uploads, id));
  for (Sound **at = &audio->sounds; *at; at = &(*at)->next) {
    Sound *decoded = *at;
    if (!decoded->loaded || decoded->resource != id) {
      continue;
    }
    for (Voice **voice = &audio->voices; *voice;) {
      int uses = 0;
      for (size_t i = 0; i < (*voice)->part_count; i++) {
        uses |= (*voice)->parts[i].sound == decoded;
      }
      if (uses) {
        finish(voice);
      } else {
        voice = &(*voice)->next;
      }
    }
    *at = decoded->next;
    audio->sound_bytes -= pcm_bytes(&decoded->pcm);
    free_sound(decoded);
    return;
  }
}

/* A sound that decodes from READER while it plays. Takes the reader. */
static Sound *streamed_sound(FilesReader *reader) {
  AudioStream *probe = reader ? audio_stream_open(reader) : NULL;
  size_t frames = probe ? audio_frames(audio_stream_duration(probe), SIZE_MAX) : 0;
  audio_stream_close(probe);
  Sound *sound = frames ? calloc(1, sizeof *sound) : NULL;
  if (!sound) {
    files_reader_dispose(reader);
    return NULL;
  }
  sound->reader = reader;
  sound->stream_frames = frames;
  sound->loaded = 1;
  return sound;
}

/* MPEG-1 or MPEG-2 audio, Layer II or III, with or without an ID3 tag. */
static int mpeg_audio(const unsigned char *bytes, size_t size) {
  if (size < 4) {
    return 0;
  }
  int layer = bytes[1] >> 1 & 3;
  return !memcmp(bytes, "ID3", 3) ||
         (bytes[0] == 0xff && (bytes[1] & 0xf0) == 0xf0 && (layer == 1 || layer == 2) &&
          bytes[2] >> 4 != 15 && (bytes[2] & 12) != 12);
}

/* Music is long and compressed, so keep its bytes and decode while playing. */
static Sound *stream_upload(const AudioUpload *upload) {
  FILE *file = tmpfile();
  if (!file) {
    return NULL;
  }
  FilesReader *reader = NULL;
  if (fwrite(upload->bytes, 1, upload->size, file) == upload->size && !fflush(file)) {
    reader = files_reader_from_descriptor(fileno(file));
  }
  fclose(file);
  return streamed_sound(reader);
}

/* The worker owns its encoded buffer. Neither decoding nor file I/O holds
 * the mixer lock or accesses the caller's runtime. */
static Sound *decode_upload(const AudioUpload *upload) {
  if (mpeg_audio(upload->bytes, upload->size)) {
    return stream_upload(upload);
  }
  Sound *decoded = calloc(1, sizeof *decoded);
  if (!decoded) {
    return NULL;
  }
  if (!audio_decode_limited(upload->bytes, upload->size, &decoded->pcm,
                            CACHE_BYTES / (AUDIO_CHANNELS * sizeof(float))) ||
      !decoded->pcm.frames) {
    free_sound(decoded);
    return NULL;
  }
  decoded->loaded = 1;
  return decoded;
}

enum { DECODE_PENDING = 1, DECODE_COMPLETE };

static AudioUpload *next_upload(Audio *audio) {
  AudioUpload *oldest = NULL;
  for (int i = 0; i < AUDIO_UPLOAD_SLOTS; i++) {
    AudioUpload *slot = &audio->uploads.slots[i];
    if (slot->finished == DECODE_PENDING && (!oldest || slot->id < oldest->id)) {
      oldest = slot;
    }
  }
  return oldest;
}

static void *decode_uploads(void *state) {
  Audio *audio = state;
  pthread_mutex_lock(&audio->lock);
  while (!audio->decoder_closing) {
    AudioUpload *slot = next_upload(audio);
    if (!slot) {
      pthread_cond_wait(&audio->decode_wake, &audio->lock);
      continue;
    }
    AudioUpload job = *slot;
    slot->bytes = NULL;
    pthread_mutex_unlock(&audio->lock);
    Sound *decoded = decode_upload(&job);
    free(job.bytes);
    pthread_mutex_lock(&audio->lock);
    /* A cancelled slot can already belong to a later request. IDs never
     * repeat, so an obsolete result cannot replace the new sound. */
    if (!audio->decoder_closing && slot->id == job.id) {
      slot->finished = DECODE_COMPLETE;
      if (decoded) {
        size_t bytes = pcm_bytes(&decoded->pcm);
        evict(audio, bytes);
        if (bytes <= CACHE_BYTES && audio->sound_bytes <= CACHE_BYTES - bytes) {
          decoded->resource = job.id;
          decoded->last_used = ++audio->tick;
          decoded->next = audio->sounds;
          audio->sounds = decoded;
          audio->sound_bytes += bytes;
          continue;
        }
      }
    }
    if (decoded) {
      free_sound(decoded);
    }
  }
  pthread_mutex_unlock(&audio->lock);
  return NULL;
}

/* Called with the audio lock held. A service has at most one decoder and
 * uses the existing bounded upload slots as its queue. */
static int queue_upload(Audio *audio, AudioUpload *upload) {
  if (!upload || upload->finished || upload->used != upload->size) {
    return 0;
  }
  if (!audio->decoder_started) {
    if (pthread_create(&audio->decoder, NULL, decode_uploads, audio)) {
      return 0;
    }
    audio->decoder_started = 1;
  }
  upload->finished = DECODE_PENDING;
  pthread_cond_signal(&audio->decode_wake);
  return 1;
}

static ZxValue field(ZxRuntime *runtime, ZxValue value, const char *name) {
  return value.type == ZX_OBJECT ? zx_get(runtime, value, zx_utf8(runtime, name))
                                 : zx_void();
}

static int is(ZxValue value, const char *expected) {
  if (value.type != ZX_STRING || value.heap->length != strlen(expected)) {
    return 0;
  }
  for (size_t i = 0; i < value.heap->length; i++) {
    if (value.heap->text[i] != (unsigned char)expected[i]) {
      return 0;
    }
  }
  return 1;
}

static double number(ZxValue value, double fallback) {
  return value.type == ZX_NUMBER && isfinite(value.number) ? value.number : fallback;
}

static Voice **find(Audio *audio, double id) {
  for (Voice **at = &audio->voices; *at; at = &(*at)->next) {
    if ((*at)->id == id) {
      return at;
    }
  }
  return NULL;
}

/* JSON uses a decimal point in every locale. */
static ZxValue reply(ZxRuntime *runtime, const char *format, double value) {
  char text[96];
  NumericLocale locale = numeric_locale_enter();
  snprintf(text, sizeof text, format, value);
  numeric_locale_leave(locale);
  return zx_utf8(runtime, text);
}

/*
 * Fills VOICE from PARTS: {sound, start, duration} ranges in seconds, or
 * {silence} seconds; the caller holds the lock. Returns a problem or NULL.
 * Queue voices may have no parts yet.
 */
static const char *sequence(Audio *audio, ZxRuntime *runtime, ZxValue parts,
                            Voice *voice) {
  size_t count = parts.type == ZX_ARRAY ? parts.heap->length : 0;
  if (count > AUDIO_MAX_PARTS || (!count && !voice->queue)) {
    return "request";
  }
  if (!count) {
    return NULL;
  }
  voice->parts = calloc(count, sizeof *voice->parts);
  if (!voice->parts) {
    return "memory";
  }
  for (size_t i = 0; i < count; i++) {
    ZxValue item = parts.heap->items[i];
    double silence = number(field(runtime, item, "silence"), -1);
    Part *part = &voice->parts[voice->part_count];
    if (silence >= 0) {
      if (silence > AUDIO_MAX_SILENCE) {
        return "request";
      }
      *part = (Part){NULL, 0, audio_frames(silence, AUDIO_MAX_SILENCE * AUDIO_RATE)};
    } else {
      Sound *decoded = sound(audio, number(field(runtime, item, "sound"), -1));
      if (!decoded) {
        return "sound";
      }
      double begin = number(field(runtime, item, "start"), 0);
      double length = number(field(runtime, item, "duration"), -1);
      size_t total = sound_frames(decoded);
      size_t first = audio_frames(begin, total);
      size_t frames = total - first;
      if (length >= 0) {
        frames = audio_frames(length, frames);
      }
      *part = (Part){decoded, first, frames};
      decoded->users++;
    }
    voice->part_count++;
  }
  for (size_t i = 0; i < voice->part_count; i++) {
    if (voice->parts[i].frames) {
      return NULL;
    }
  }
  return voice->queue ? NULL : "request";
}

/* Applies the shared voice fields of a play or update request. */
static void effect_name(ZxRuntime *r, ZxValue value, char name[32]) {
  name[0] = 0;
  if (value.type != ZX_STRING || value.heap->length >= 32) {
    return;
  }
  size_t n;
  char *utf8 = zx_to_utf8_bytes(r, value, &n);
  if (n < 32 && !memchr(utf8, 0, n)) {
    memcpy(name, utf8, n);
    name[n] = 0;
  }
  free(utf8);
}

/* Compute coefficients only on a parameter change, outside the audio callback.
   Updating position or gain must preserve the filter delay line. */
static void set_voice_filter(VoiceFilter *f, ZxValue kind, double low, double high) {
  if (kind.type != ZX_STRING) {
    return;
  }
  int type = FILTER_NONE;
  for (int i = 0; i < 3; i++) {
    if (is(kind, filter_type_names[i])) {
      type = i + 1;
      break;
    }
  }
  if (type == f->type && f->low == low && f->high == high) {
    return;
  }
  f->type = type;
  f->low = low;
  f->high = high;
  if (!type) {
    return;
  }
  double lo = 20 * pow(1000, 1 - clamp(low, 0, 1));
  double hi = 50 * pow(440, clamp(high, 0, 1));
  if (type == FILTER_LOWPASS) {
    biquad_lowpass(f->channels, hi, 0.7071);
  } else if (type == FILTER_HIGHPASS) {
    biquad_highpass(f->channels, lo, 0.7071);
  } else {
    biquad_bandpass(f->channels, sqrt(lo * hi), 1);
  }
  f->channels[1] = f->channels[0];
}

static void apply_voice(ZxRuntime *runtime, ZxValue request, Voice *voice) {
  double rate = number(field(runtime, request, "rate"), 0);
  if (rate > 0) {
    voice->rate = rate;
  }
  double left = number(field(runtime, request, "leftGain"), -1);
  double right = number(field(runtime, request, "rightGain"), -1);
  if (left >= 0) {
    voice->left_gain = audio_volume(left);
  }
  if (right >= 0) {
    voice->right_gain = audio_volume(right);
  }

  static const char *const names[3][3] = {
      {"x", "y", "z"}, {"vx", "vy", "vz"}, {"dx", "dy", "dz"}};
  double *targets[] = {voice->pos, voice->vel, voice->dir};
  for (size_t i = 0; i < 3; i++) {
    for (size_t j = 0; j < 3; j++) {
      ZxValue v = field(runtime, request, names[i][j]);
      if (v.type == ZX_NUMBER) {
        targets[i][j] = v.number;
      }
    }
  }
  double cone = number(field(runtime, request, "coneInner"), -1);
  if (cone >= 0) {
    voice->cone_inner = cone;
  }
  cone = number(field(runtime, request, "coneOuter"), -1);
  if (cone >= 0) {
    voice->cone_outer = cone;
  }
  cone = number(field(runtime, request, "coneOuterGain"), -1);
  if (cone >= 0) {
    voice->cone_outer_gain = cone;
  }
  cone = number(field(runtime, request, "coneOuterHigh"), -1);
  if (cone >= 0) {
    voice->cone_outer_high = cone;
  }
  double value = number(field(runtime, request, "rolloff"), -1);
  if (value >= 0) {
    voice->rolloff = value;
  }
  value = number(field(runtime, request, "refDist"), -1);
  if (value >= 0) {
    voice->ref_dist = value;
  }
  value = number(field(runtime, request, "maxDist"), -1);
  if (value >= 0) {
    voice->max_dist = value;
  }
  value = number(field(runtime, request, "air"), -1);
  if (value >= 0) {
    voice->air = value;
  }
  value = number(field(runtime, request, "minVolume"), -1);
  if (value >= 0) {
    voice->min_volume = value;
  }
  value = number(field(runtime, request, "maxVolume"), -1);
  if (value >= 0) {
    voice->max_volume = value;
  }
  ZxValue relative = field(runtime, request, "relative");
  if (relative.type == ZX_BOOLEAN) {
    voice->relative = relative.number != 0;
  }
  ZxValue loop = field(runtime, request, "loop");
  if (loop.type == ZX_BOOLEAN && !voice->queue) {
    voice->loop = loop.number != 0;
  }
  set_voice_filter(&voice->direct, field(runtime, request, "filter"),
                   number(field(runtime, request, "filterLow"), 1),
                   number(field(runtime, request, "filterHigh"), 1));
  set_voice_filter(&voice->wet, field(runtime, request, "sendFilter"),
                   number(field(runtime, request, "sendLow"), 1),
                   number(field(runtime, request, "sendHigh"), 1));
  value = number(field(runtime, request, "filterVolume"), -1);
  if (value >= 0) {
    voice->filter_volume = value;
  }
  ZxValue send = field(runtime, request, "send");
  if (send.type == ZX_STRING) {
    effect_name(runtime, send, voice->send);
  }
  value = number(field(runtime, request, "sendVolume"), -1);
  if (value >= 0) {
    voice->send_volume = value;
  }
}

static EffectBus *bus_find(Audio *audio, const char *name) {
  for (EffectBus *at = audio->effects; at; at = at->next) {
    if (!strcmp(at->name, name)) {
      return at;
    }
  }
  return NULL;
}

static int effect_type_of(ZxValue value) {
  if (value.type != ZX_STRING) {
    return -1;
  }
  for (size_t i = 0; i < sizeof effect_type_names / sizeof *effect_type_names; i++) {
    if (is(value, effect_type_names[i])) {
      return (int)i;
    }
  }
  return -1;
}

/* Parses {name: value} effect settings against the EFX spec; stores clamped
   values into BUS and returns a problem string or NULL. */
static const char *effect_params(ZxRuntime *runtime, int type, ZxValue settings,
                                 const float *seed, float *out) {
  const EffectParam *spec = effect_specs[type].params;
  size_t count = effect_specs[type].count;
  (void)runtime;
  float values[12] = {0};
  values[P_VOLUME] = seed ? seed[P_VOLUME] : 1;
  for (size_t i = 0; i < count; i++) {
    values[spec[i].slot] = seed ? seed[spec[i].slot] : spec[i].initial;
  }
  if (settings.type == ZX_OBJECT) {
    for (size_t i = 0; i < settings.heap->length; i++) {
      ZxValue key = settings.heap->keys[i], item = settings.heap->items[i];
      const EffectParam *found = NULL;
      if (is(key, "volume")) {
        if (item.type != ZX_NUMBER) {
          return "type";
        }
        values[P_VOLUME] = (float)clamp(item.number, 0, 1);
        continue;
      }
      for (size_t k = 0; k < count; k++) {
        if (is(key, spec[k].name)) {
          found = &spec[k];
          break;
        }
      }
      if (!found) {
        return "param";
      }
      if (found->kind == 1) {
        int wave = -1;
        for (size_t w = 0; w < 4; w++) {
          if (is(item, waveform_names[w])) {
            wave = (int)w;
            break;
          }
        }
        if (wave < 0) {
          return "type";
        }
        values[found->slot] = (float)wave;
      } else if (found->kind == 2) {
        if (item.type != ZX_BOOLEAN) {
          return "type";
        }
        values[found->slot] = item.number != 0 ? 1 : 0;
      } else {
        if (item.type != ZX_NUMBER) {
          return "type";
        }
        values[found->slot] = (float)clamp(item.number, found->min, found->max);
      }
    }
  }
  memcpy(out, values, sizeof values);
  return NULL;
}

/* Called on the application thread. Never retain a VM value in the mixer. */
static ZxValue exchange_mix(ZxRuntime *runtime, void *state, ZxValue request) {
  Audio *audio = state;
  if (request.type != ZX_ARRAY || request.heap->length < 1) {
    return zx_void();
  }
  ZxValue *args = request.heap->items;
  size_t length = request.heap->length;
  if (length == 4 && is(args[0], "opusCreate")) {
    return audio_encoder_create(&audio->encoders, &audio->next_encoder, args);
  }
  if ((length == 4 && is(args[0], "opusEncode")) ||
      (length == 2 && is(args[0], "opusDestroy"))) {
    for (AudioEncoder **link = &audio->encoders; *link; link = &(*link)->next) {
      if (args[1].type == ZX_NUMBER && (*link)->id == args[1].number) {
        if (length == 4) {
          return audio_encode(runtime, *link, args[2], args[3]);
        }
        audio_encoder_destroy(link);
        return zx_number(OPUS_OK);
      }
    }
    return zx_number(OPUS_INVALID_STATE);
  }
#ifndef __ANDROID__
  /* Virtual reads can reenter the service. Keep them outside the mixer lock. */
  if (length == 5 && is(args[0], "sfOpen")) {
    return vio_open(runtime, &audio->inputs, &audio->next_input, args);
  }
  if (length == 2 && is(args[0], "sfClose") && args[1].type == ZX_NUMBER) {
    for (VirtualInput **link = &audio->inputs; *link; link = &(*link)->next) {
      if ((*link)->id == args[1].number) {
        return zx_number(vio_close(link));
      }
    }
    return zx_void();
  }
#endif
  ZxValue result = zx_void();
  pthread_mutex_lock(&audio->lock);
  if (audio->processing) {
    check_mix_deadlines(audio);
  }
  /* Linux opens the stream on the mixer thread. Accept the processor once
   * that thread has started. It cannot request blocks before connecting,
   * and a failed connection still reaches mixRead and mixStop via broken. */
  if (length == 2 && is(args[0], "mixStart") && args[1].type == ZX_FUNCTION &&
      audio->started && !audio->broken && !audio->closing && !audio->processing) {
    audio->processing = 1;
    pthread_cond_signal(&audio->wake);
    result = zx_number(1);
  } else if (length == 1 && is(args[0], "mixStop")) {
    clear_mix(audio);
    result = zx_boolean(!audio->broken);
  } else if (audio->processing && length == 1 && is(args[0], "mixFail")) {
    audio->broken = 1;
    pthread_cond_signal(&audio->wake);
    result = zx_boolean(1);
  } else if (audio->broken) {
    result = zx_boolean(0);
  } else if (audio->processing && length == 1 && is(args[0], "mixRead")) {
    result = zx_boolean(1); // Healthy, with no block pending yet.
    MixSlot *next = NULL;
    for (int i = 0; i < MIX_SLOTS; i++) {
      MixSlot *slot = &audio->mix[i];
      if (slot->state == MIX_PENDING && (!next || slot->sequence < next->sequence)) {
        next = slot;
      }
    }
    if (next) {
      ZxValue values[1 + BLOCK_FRAMES * AUDIO_CHANNELS];
      next->state = MIX_TAKEN;
      values[0] = zx_number((double)next->sequence);
      for (size_t i = 0; i < BLOCK_FRAMES * AUDIO_CHANNELS; i++) {
        values[1 + i] = zx_number(next->samples[i]);
      }
      pthread_mutex_unlock(&audio->lock);
      return zx_array(runtime, values, 1 + BLOCK_FRAMES * AUDIO_CHANNELS);
    }
  } else if (audio->processing && length == 2 && is(args[0], "mixWrite") &&
             args[1].type == ZX_ARRAY &&
             args[1].heap->length == 1 + BLOCK_FRAMES * AUDIO_CHANNELS) {
    const ZxValue *values = args[1].heap->items;
    for (int i = 0; i < MIX_SLOTS; i++) {
      MixSlot *slot = &audio->mix[i];
      if (slot->state != MIX_TAKEN || values[0].type != ZX_NUMBER ||
          values[0].number != (double)slot->sequence) {
        continue;
      }
      size_t j = 0;
      for (; j < BLOCK_FRAMES * AUDIO_CHANNELS; j++) {
        ZxValue v = values[1 + j];
        if (v.type != ZX_NUMBER || !isfinite((float)v.number)) {
          break;
        }
        slot->samples[j] = (float)v.number;
      }
      if (j == BLOCK_FRAMES * AUDIO_CHANNELS) {
        slot->state = MIX_READY;
        pthread_cond_signal(&audio->wake);
        result = zx_boolean(1);
      }
      break;
    }
  }
  pthread_mutex_unlock(&audio->lock);
  return result;
}

static ZxValue call(ZxRuntime *runtime, void *state, ZxValue input) {
  Audio *audio = state;
  if (input.type != ZX_STRING || input.heap->length > 65536) {
    return zx_utf8(runtime, "{\"error\":\"request\"}");
  }
  ZiranJsonHostResult parsed = ziran_json_host_read(runtime, input);
  if (parsed.error) {
    return zx_utf8(runtime, "{\"error\":\"request\"}");
  }
  ZxValue request = parsed.value;
  ZxValue op = field(runtime, request, "op");
  ZxValue result = zx_utf8(runtime, "{}");

  pthread_mutex_lock(&audio->lock);
  if (is(op, "deviceOpen")) {
    result = zx_utf8(runtime,
                     start(audio) ? "{\"ready\":true}" : "{\"error\":\"unavailable\"}");
  } else if (is(op, "deviceReady")) {
    result = zx_utf8(runtime, audio->started && !audio->broken && audio->stream
                                  ? "{\"ready\":true}"
                                  : "{\"ready\":false}");
  } else if (is(op, "deviceClose")) {
    close_output(audio);
  } else if (is(op, "masterVolume")) {
    audio->master_volume = audio_volume(number(field(runtime, request, "volume"), 1));
  } else if (is(op, "masterState")) {
    result = reply(runtime, "{\"volume\":%.9g}", audio->master_volume);
  } else if (is(op, "pcmBegin")) {
    double frames = number(field(runtime, request, "frames"), 0);
    size_t bytes =
        frames > 0 && frames <= AUDIO_PCM_MAX_FRAMES && frames == floor(frames)
            ? (size_t)frames * AUDIO_CHANNELS * sizeof(float)
            : 0;
    if (bytes) {
      evict(audio, bytes);
    }
    Sound *decoded = bytes && audio->sound_bytes <= CACHE_BYTES - bytes &&
                             audio->uploads.next < UINT32_MAX
                         ? calloc(1, sizeof *decoded)
                         : NULL;
    if (decoded) {
      decoded->pcm.samples = calloc((size_t)frames * AUDIO_CHANNELS, sizeof(float));
      if (!decoded->pcm.samples) {
        free(decoded);
        decoded = NULL;
      }
    }
    if (!decoded) {
      result = zx_utf8(runtime, "{\"error\":\"pcm\"}");
    } else {
      decoded->resource = ++audio->uploads.next;
      decoded->pcm.frames = (size_t)frames;
      decoded->loaded = decoded->mutable_pcm = 1;
      decoded->next = audio->sounds;
      audio->sounds = decoded;
      audio->sound_bytes += bytes;
      result = reply(runtime, "{\"id\":%.0f}", decoded->resource);
    }
  } else if (is(op, "pcmWrite")) {
    Sound *decoded = sound(audio, number(field(runtime, request, "id"), -1));
    double offset = number(field(runtime, request, "offset"), -1);
    ZxValue samples = field(runtime, request, "samples");
    size_t count = samples.type == ZX_ARRAY ? samples.heap->length : 0;
    int valid = decoded && decoded->mutable_pcm && count && count % 2 == 0 &&
                count <= AUDIO_PCM_CHUNK_FRAMES * AUDIO_CHANNELS && offset >= 0 &&
                offset == floor(offset) && offset <= decoded->pcm.frames &&
                count / AUDIO_CHANNELS <= decoded->pcm.frames - (size_t)offset;
    for (size_t i = 0; valid && i < count; i++) {
      ZxValue sample = samples.heap->items[i];
      valid = sample.type == ZX_NUMBER && isfinite(sample.number) &&
              fabs(sample.number) <= 3.4028234663852886e38;
    }
    if (!valid) {
      result = zx_utf8(runtime, "{\"error\":\"pcm\"}");
    } else {
      for (size_t i = 0; i < count; i++) {
        decoded->pcm.samples[(size_t)offset * AUDIO_CHANNELS + i] =
            (float)samples.heap->items[i].number;
      }
      result = zx_utf8(runtime, "{\"ok\":true}");
    }
  } else if (is(op, "loadBegin")) {
    AudioUpload *upload =
        audio_upload_begin(&audio->uploads, number(field(runtime, request, "size"), 0));
    if (!upload) {
      result = zx_utf8(runtime, "{\"error\":\"load\"}");
    } else {
      result = reply(runtime, "{\"id\":%.0f}", upload->id);
    }
  } else if (is(op, "loadChunk")) {
    AudioUpload *upload =
        audio_upload_find(&audio->uploads, number(field(runtime, request, "id"), 0));
    if (!audio_upload_chunk(runtime, upload,
                            number(field(runtime, request, "offset"), -1),
                            field(runtime, request, "bytes"))) {
      result = zx_utf8(runtime, "{\"error\":\"chunk\"}");
    } else {
      result = zx_utf8(runtime, "{\"ok\":true}");
    }
  } else if (is(op, "loadFinish")) {
    AudioUpload *upload =
        audio_upload_find(&audio->uploads, number(field(runtime, request, "id"), 0));
    if (!queue_upload(audio, upload)) {
      result = zx_utf8(runtime, "{\"error\":\"load\"}");
    } else {
      result = zx_utf8(runtime, "{\"ok\":true}");
    }
  } else if (is(op, "loadPoll")) {
    double id = number(field(runtime, request, "id"), 0);
    AudioUpload *upload = audio_upload_find(&audio->uploads, id);
    Sound *decoded = id >= AUDIO_LOAD_ID_MIN ? sound(audio, id) : NULL;
    if (upload && upload->finished == DECODE_PENDING) {
      result = zx_utf8(runtime, "{\"pending\":true}");
    } else if (decoded && decoded->reader) {
      result = reply(runtime, "{\"sound\":%.0f}", id);
      audio_upload_drop(upload);
    } else if (!upload || !upload->finished) {
      result = zx_utf8(runtime, "{\"error\":\"load\"}");
    } else {
      result = decoded ? reply(runtime, "{\"sound\":%.0f}", id)
                       : zx_utf8(runtime, "{\"error\":\"decode\"}");
      audio_upload_drop(upload);
    }
  } else if (is(op, "unload")) {
    unload(audio, number(field(runtime, request, "id"), 0));
  } else if (is(op, "play") || is(op, "sequence")) {
    double volume = number(field(runtime, request, "volume"), 1);
    int loop = field(runtime, request, "loop").type == ZX_BOOLEAN &&
               zx_truth(field(runtime, request, "loop"));
    int queue = zx_truth(field(runtime, request, "queue"));
    Voice *voice = calloc(1, sizeof *voice);
    const char *problem = voice ? NULL : "memory";
    if (voice) {
      voice->queue = queue;
      voice->rate = 1;
      voice->left_gain = voice->right_gain = 1;
      voice->cone_inner = voice->cone_outer = 360;
      voice->cone_outer_gain = 0;
      voice->cone_outer_high = 1;
      voice->rolloff = voice->ref_dist = 1;
      voice->max_dist = 1000000;
      voice->min_volume = 0;
      voice->max_volume = 4;
      voice->filter_volume = 1;
      voice->send_volume = 1;
      voice->mono = number(field(runtime, request, "mono"), 0) != 0;
      voice->paused = zx_truth(field(runtime, request, "paused"));
      apply_voice(runtime, request, voice);
    }
    if (voice && is(op, "play") && !queue) {
      Sound *decoded = sound(audio, number(field(runtime, request, "sound"), -1));
      voice->parts = decoded ? calloc(1, sizeof *voice->parts) : NULL;
      if (!decoded) {
        problem = "sound";
      } else if (!voice->parts) {
        problem = "memory";
      } else {
        voice->parts[0] = (Part){decoded, 0, sound_frames(decoded)};
        voice->part_count = 1;
        decoded->users++;
      }
    } else if (voice) {
      problem = sequence(audio, runtime, field(runtime, request, "parts"), voice);
    }
    if (!problem && !start(audio)) {
      problem = "unavailable";
    }
    if (problem) {
      if (voice) {
        Voice *list = voice;
        voice->next = NULL;
        finish(&list);
      }
      char text[48];
      snprintf(text, sizeof text, "{\"error\":\"%s\"}", problem);
      result = zx_utf8(runtime, text);
    } else {
      voice->id = ++audio->next_id;
      voice->volume = (float)audio_volume(volume);
      voice->loop = loop;
      voice->next = audio->voices;
      audio->voices = voice;
      pthread_cond_signal(&audio->wake);
      result = reply(runtime, "{\"id\":%.0f}", voice->id);
    }
  } else if (is(op, "stop")) {
    Voice **at = find(audio, number(field(runtime, request, "id"), -1));
    if (at) {
      finish(at);
    }
  } else if (is(op, "pause") || is(op, "resume")) {
    Voice **at = find(audio, number(field(runtime, request, "id"), -1));
    if (at) {
      (*at)->paused = is(op, "pause");
      pthread_cond_signal(&audio->wake);
    }
  } else if (is(op, "stopAll")) {
    while (audio->voices) {
      finish(&audio->voices);
    }
  } else if (is(op, "playing")) {
    Voice **slot = find(audio, number(field(runtime, request, "id"), -1));
    int playing = slot && !(*slot)->paused && (*slot)->part < (*slot)->part_count;
    result = zx_utf8(runtime, playing ? "{\"playing\":true}" : "{\"playing\":false}");
  } else if (is(op, "volume")) {
    Voice **at = find(audio, number(field(runtime, request, "id"), -1));
    double volume = number(field(runtime, request, "volume"), 1);
    if (at) {
      (*at)->volume = (float)audio_volume(volume);
    }
  } else if (is(op, "duration")) {
    Sound *decoded = sound(audio, number(field(runtime, request, "sound"), -1));
    result = decoded ? reply(runtime, "{\"seconds\":%.6f}",
                             (double)sound_frames(decoded) / AUDIO_RATE)
                     : zx_utf8(runtime, "{\"error\":\"sound\"}");
  } else if (is(op, "voiceInfo")) {
    Voice **at = find(audio, number(field(runtime, request, "id"), -1));
    if (!at) {
      result = zx_utf8(runtime, "{\"error\":\"voice\"}");
    } else {
      Voice *voice = *at;
      ZxValue keys[] = {zx_utf8(runtime, "volume"), zx_utf8(runtime, "rate"),
                        zx_utf8(runtime, "leftGain"), zx_utf8(runtime, "rightGain")};
      ZxValue values[] = {zx_number(voice->volume), zx_number(voice->rate),
                          zx_number(voice->left_gain), zx_number(voice->right_gain)};
      result = audio_wire(runtime, zx_object(runtime, keys, values, 4));
    }
  } else if (is(op, "voiceState")) {
    Voice **at = find(audio, number(field(runtime, request, "id"), -1));
    if (!at) {
      result = zx_utf8(runtime, "{\"error\":\"voice\"}");
    } else {
      apply_voice(runtime, request, *at);
    }
  } else if (is(op, "tell")) {
    Voice **at = find(audio, number(field(runtime, request, "id"), -1));
    result = at ? reply(runtime, "{\"frames\":%.0f}", (*at)->base + (*at)->position)
                : zx_utf8(runtime, "{\"error\":\"voice\"}");
  } else if (is(op, "seek")) {
    Voice **at = find(audio, number(field(runtime, request, "id"), -1));
    if (!at) {
      result = zx_utf8(runtime, "{\"error\":\"voice\"}");
    } else {
      Voice *voice = *at;
      double frames = number(field(runtime, request, "seconds"), 0) * AUDIO_RATE;
      double total = 0;
      for (size_t i = 0; i < voice->part_count; i++) {
        total += (double)voice->parts[i].frames;
      }
      frames = clamp(frames, 0, total);
      size_t index = voice->part_count;
      double before = 0;
      for (size_t i = 0; i < voice->part_count; i++) {
        if (frames < before + (double)voice->parts[i].frames) {
          index = i;
          break;
        }
        before += (double)voice->parts[i].frames;
      }
      voice->part = index;
      voice->base = before;
      voice->position = frames - before;
      audio_stream_close(voice->decoder);
      voice->decoder = NULL;
      voice->stream_count = 0;
    }
  } else if (is(op, "queue")) {
    Voice **at = find(audio, number(field(runtime, request, "id"), -1));
    ZxValue parts = field(runtime, request, "parts");
    size_t count = parts.type == ZX_ARRAY ? parts.heap->length : 0;
    if (!at || !(*at)->queue || !count || count > MAX_QUEUED_PARTS) {
      result = zx_utf8(runtime, "{\"error\":\"voice\"}");
    } else {
      Voice *voice = *at;
      Part pending[MAX_QUEUED_PARTS];
      size_t ready = 0;
      const char *problem = NULL;
      for (size_t i = 0; i < count && !problem; i++) {
        ZxValue item = parts.heap->items[i];
        double silence = number(field(runtime, item, "silence"), -1);
        Part *part = &pending[i];
        if (silence >= 0) {
          if (silence > AUDIO_MAX_SILENCE) {
            problem = "request";
          } else {
            *part =
                (Part){NULL, 0, audio_frames(silence, AUDIO_MAX_SILENCE * AUDIO_RATE)};
          }
        } else {
          Sound *decoded = sound(audio, number(field(runtime, item, "sound"), -1));
          if (!decoded) {
            problem = "sound";
          } else {
            double begin = number(field(runtime, item, "start"), 0);
            double length = number(field(runtime, item, "duration"), -1);
            size_t total = sound_frames(decoded);
            size_t first = audio_frames(begin, total);
            size_t frames =
                length >= 0 ? audio_frames(length, total - first) : total - first;
            *part = (Part){decoded, first, frames};
            /* In use from here on, or decoding the next one could free it. */
            decoded->users++;
          }
        }
        ready += !problem;
      }
      size_t played = voice->part < voice->part_count ? voice->part : voice->part_count;
      size_t kept = voice->part_count - played;
      if (!problem && kept + count > MAX_QUEUED_PARTS) {
        problem = "full";
      }
      Part *grown = problem ? NULL : malloc((kept + count) * sizeof *voice->parts);
      if (!grown) {
        for (size_t i = 0; i < ready; i++) {
          if (pending[i].sound) {
            pending[i].sound->users--;
          }
        }
        char text[48];
        snprintf(text, sizeof text, "{\"error\":\"%s\"}", problem ? problem : "memory");
        result = zx_utf8(runtime, text);
      } else {
        for (size_t i = 0; i < played; i++) {
          if (voice->parts[i].sound) {
            voice->parts[i].sound->users--;
          }
        }
        if (kept) {
          memcpy(grown, voice->parts + played, kept * sizeof *voice->parts);
        }
        free(voice->parts);
        voice->parts = grown;
        memcpy(voice->parts + kept, pending, count * sizeof *voice->parts);
        voice->part_count = kept + count;
        voice->part = 0;
        pthread_cond_signal(&audio->wake);
        result = reply(runtime, "{\"queued\":%.0f}", (double)count);
      }
    }
  } else if (is(op, "pauseAll")) {
    size_t count = 0;
    for (Voice *voice = audio->voices; voice; voice = voice->next) {
      count += !voice->paused;
    }
    ZxValue ids[count ? count : 1];
    size_t used = 0;
    for (Voice *voice = audio->voices; voice; voice = voice->next) {
      if (!voice->paused) {
        voice->paused = 1;
        ids[used++] = zx_number(voice->id);
      }
    }
    ZxValue list = zx_array(runtime, used ? ids : NULL, used);
    ZxValue key = zx_utf8(runtime, "ids");
    ZxValue object = zx_object(runtime, &key, &list, 1);
    result = audio_wire(runtime, object);
  } else if (is(op, "activeCount")) {
    size_t count = 0;
    for (Voice *voice = audio->voices; voice; voice = voice->next) {
      count += !(voice->queue && !voice->loop && voice->part >= voice->part_count);
    }
    result = reply(runtime, "{\"count\":%.0f}", (double)count);
  } else if (is(op, "listener")) {
    static const char *const names[4][3] = {
        {"x", "y", "z"}, {"vx", "vy", "vz"}, {"fx", "fy", "fz"}, {"ux", "uy", "uz"}};
    double *groups[4] = {audio->listener_pos, audio->listener_vel, audio->listener_fwd,
                         audio->listener_up};
    for (size_t g = 0; g < 4; g++) {
      for (size_t a = 0; a < 3; a++) {
        ZxValue value = field(runtime, request, names[g][a]);
        if (value.type == ZX_NUMBER) {
          groups[g][a] = value.number;
        }
      }
    }
    ZxValue scale = field(runtime, request, "doppler");
    if (scale.type == ZX_NUMBER) {
      audio->doppler = scale.number;
    }
  } else if (is(op, "listenerState")) {
    static const char *const names[] = {"x",  "y",  "z",     "vx",     "vy",
                                        "vz", "fx", "fy",    "fz",     "ux",
                                        "uy", "uz", "model", "doppler"};
    double *groups[4] = {audio->listener_pos, audio->listener_vel, audio->listener_fwd,
                         audio->listener_up};
    ZxValue keys[14], values[14];
    size_t used = 0;
    for (size_t g = 0; g < 4; g++) {
      for (size_t a = 0; a < 3; a++) {
        keys[used] = zx_utf8(runtime, names[used]);
        values[used++] = zx_number(groups[g][a]);
      }
    }
    keys[used] = zx_utf8(runtime, names[used]);
    values[used++] = zx_utf8(runtime, distance_names[audio->distance_model]);
    keys[used] = zx_utf8(runtime, names[used]);
    values[used++] = zx_number(audio->doppler);
    result = audio_wire(runtime, zx_object(runtime, keys, values, used));
  } else if (is(op, "distanceModel")) {
    ZxValue model = field(runtime, request, "model");
    int found = -1;
    for (size_t i = 0; i < sizeof distance_names / sizeof *distance_names; i++) {
      if (is(model, distance_names[i])) {
        found = (int)i;
        break;
      }
    }
    if (found < 0) {
      result = zx_utf8(runtime, "{\"error\":\"model\"}");
    } else {
      audio->distance_model = found;
    }
  } else if (is(op, "effectDefine")) {
    ZxValue name = field(runtime, request, "name");
    int type = effect_type_of(field(runtime, request, "type"));
    int merge = zx_truth(field(runtime, request, "merge"));
    char text[32] = {0};
    effect_name(runtime, name, text);
    if (!text[0]) {
      result = zx_utf8(runtime, "{\"error\":\"name\"}");
    } else if (type < 0) {
      result = zx_utf8(runtime, "{\"error\":\"type\"}");
    } else {
      EffectBus *bus = bus_find(audio, text);
      size_t count = 0;
      for (EffectBus *at = audio->effects; at; at = at->next) {
        count++;
      }
      if (!bus && count >= MAX_SCENE_EFFECTS) {
        result = zx_utf8(runtime, "{\"error\":\"full\"}");
      } else {
        float values[12];
        const float *seed = bus && merge && bus->type == type ? bus->p : NULL;
        const char *problem = effect_params(
            runtime, type, field(runtime, request, "settings"), seed, values);
        if (problem) {
          char response[48];
          snprintf(response, sizeof response, "{\"error\":\"%s\"}", problem);
          result = zx_utf8(runtime, response);
        } else if (bus) {
          if (bus->type != type) {
            EffectBus *next = bus->next;
            void *input = bus->input;
            char saved[sizeof bus->name];
            memcpy(saved, bus->name, sizeof saved);
            memset(bus, 0, sizeof *bus);
            memcpy(bus->name, saved, sizeof saved);
            bus->input = input;
            bus->next = next;
          }
          bus->type = type;
          memcpy(bus->p, values, sizeof values);
        } else {
          bus = calloc(1, sizeof *bus);
          if (!bus) {
            result = zx_utf8(runtime, "{\"error\":\"memory\"}");
          } else {
            strcpy(bus->name, text);
            bus->input = malloc(BLOCK_FRAMES * AUDIO_CHANNELS * sizeof(float));
            if (!bus->input) {
              free(bus);
              result = zx_utf8(runtime, "{\"error\":\"memory\"}");
            } else {
              memset(bus->input, 0, BLOCK_FRAMES * AUDIO_CHANNELS * sizeof(float));
              bus->type = type;
              memcpy(bus->p, values, sizeof values);
              bus->next = audio->effects;
              audio->effects = bus;
            }
          }
        }
        /* success leaves the initial empty reply untouched */
        if (result.type == ZX_STRING && result.heap->length == 2) {
          result = zx_utf8(runtime, "{\"ok\":true}");
        }
      }
    }
  } else if (is(op, "effectRemove")) {
    ZxValue name = field(runtime, request, "name");
    char text[32] = {0};
    effect_name(runtime, name, text);
    int removed = 0;
    for (EffectBus **at = &audio->effects; *at; at = &(*at)->next) {
      if (!strcmp((*at)->name, text)) {
        EffectBus *bus = *at;
        *at = bus->next;
        removed = 1;
        free(bus->input);
        free(bus);
        break;
      }
    }
    result = zx_utf8(runtime, removed ? "{\"removed\":true}" : "{\"removed\":false}");
  } else if (is(op, "effectInfo")) {
    ZxValue name = field(runtime, request, "name");
    char text[32] = {0};
    effect_name(runtime, name, text);
    EffectBus *bus = bus_find(audio, text);
    if (!bus) {
      result = zx_utf8(runtime, "{\"error\":\"none\"}");
    } else {
      const EffectParam *spec = effect_specs[bus->type].params;
      size_t count = effect_specs[bus->type].count;
      ZxValue keys[13], values[13];
      keys[0] = zx_utf8(runtime, "type");
      values[0] = zx_utf8(runtime, effect_type_names[bus->type]);
      keys[1] = zx_utf8(runtime, "volume");
      values[1] = zx_number(bus->p[P_VOLUME]);
      size_t used = 2;
      for (size_t i = 0; i < count; i++) {
        float raw = bus->p[spec[i].slot];
        keys[used] = zx_utf8(runtime, spec[i].name);
        values[used] = spec[i].kind == 1
                           ? zx_utf8(runtime, waveform_names[(unsigned)raw % 4])
                       : spec[i].kind == 2 ? zx_boolean(raw != 0)
                                           : zx_number(raw);
        used++;
      }
      result = audio_wire(runtime, zx_object(runtime, keys, values, used));
    }
  } else if (is(op, "effectList")) {
    size_t count = 0;
    for (EffectBus *bus = audio->effects; bus; bus = bus->next) {
      count++;
    }
    ZxValue names[count ? count : 1];
    size_t used = 0;
    for (EffectBus *bus = audio->effects; bus; bus = bus->next) {
      names[used++] = zx_utf8(runtime, bus->name);
    }
    ZxValue list = zx_array(runtime, used ? names : NULL, used);
    ZxValue key = zx_utf8(runtime, "effects");
    ZxValue object = zx_object(runtime, &key, &list, 1);
    result = audio_wire(runtime, object);
  } else if (is(op, "effectSupport")) {
    char text[64];
    snprintf(text, sizeof text, "{\"supported\":true,\"scene\":%d,\"source\":%d}",
             MAX_SCENE_EFFECTS, MAX_SOURCE_EFFECTS);
    result = zx_utf8(runtime, text);
  } else if (is(op, "devices")) {
#if defined(__ANDROID__) || defined(_WIN32)
    result = zx_utf8(runtime, "{\"devices\":[]}");
#else
    result = zx_utf8(runtime, "{\"devices\":[\"default\"]}");
#endif
  } else if (is(op, "recordPermission")) {
#ifdef __ANDROID__
    result = zx_java_call(runtime, audio->microphone_permission,
                          zx_utf8(runtime, "permission"));
#else
    result = zx_utf8(runtime, "{\"granted\":true}");
#endif
  } else if (is(op, "recordStart")) {
    double rate = number(field(runtime, request, "rate"), 0);
    double bits = number(field(runtime, request, "bits"), 0);
    double channels = number(field(runtime, request, "channels"), 0);
    double samples = number(field(runtime, request, "samples"), 0);
    if ((bits != 8 && bits != 16) || (channels != 1 && channels != 2)) {
      result = zx_utf8(runtime, "{\"error\":\"format\"}");
    } else if (rate < 8000 || rate > 192000 || rate != floor(rate)) {
      result = zx_utf8(runtime, "{\"error\":\"rate\"}");
    } else if (samples < 1 || samples > 16777216 || samples != floor(samples)) {
      result = zx_utf8(runtime, "{\"error\":\"samples\"}");
    } else if (!record_start(audio, (unsigned)rate, (unsigned)bits, (unsigned)channels,
                             (size_t)samples)) {
      result = zx_utf8(runtime, "{\"error\":\"unavailable\"}");
    } else {
      result = zx_utf8(runtime, "{\"recording\":true}");
    }
  } else if (is(op, "recordPause")) {
    record_stop(audio);
  } else if (is(op, "recordStop")) {
    record_stop(audio);
    free(audio->recorder.samples);
    audio->recorder.samples = NULL;
    audio->recorder.bytes = 0;
    audio->recorder.limit = 0;
  } else if (is(op, "recordState")) {
#ifdef _WIN32
    WindowsCapture *capture = audio->recorder.stream;
    if (capture) {
      MMTIME position = {.wType = TIME_BYTES};
      if (waveInGetPosition(capture->input, &position, sizeof position) ==
              MMSYSERR_NOERROR &&
          position.wType == TIME_BYTES) {
        pthread_mutex_lock(&audio->recorder.lock);
        audio->recorder.bytes = position.u.cb > audio->recorder.limit
                                    ? audio->recorder.limit
                                    : position.u.cb;
        pthread_mutex_unlock(&audio->recorder.lock);
      }
    }
#endif
    pthread_mutex_lock(&audio->recorder.lock);
    int recording = audio->recorder.recording;
    size_t width = audio->recorder.channels * (audio->recorder.bits / 8);
    size_t frames = width ? audio->recorder.bytes / width : 0;
    unsigned rate = audio->recorder.rate, bits = audio->recorder.bits;
    unsigned channels = audio->recorder.channels;
    pthread_mutex_unlock(&audio->recorder.lock);
    char text[128];
    snprintf(text, sizeof text,
             "{\"recording\":%s,\"samples\":%zu,\"rate\":%u,\"bits\":%u,"
             "\"channels\":%u}",
             recording ? "true" : "false", frames, rate, bits, channels);
    result = zx_utf8(runtime, text);
  } else if (is(op, "recordConsume")) {
    double count = number(field(runtime, request, "count"), 0);
    Recorder *rec = &audio->recorder;
    pthread_mutex_lock(&rec->lock);
    size_t width = rec->channels * (rec->bits / 8);
    if (width && count > 0 && count <= rec->bytes / width) {
      size_t n = (size_t)count * width;
      rec->bytes -= n;
      memmove(rec->samples, rec->samples + n, rec->bytes);
    }
    pthread_mutex_unlock(&rec->lock);
  } else if (is(op, "recordData")) {
    double first = number(field(runtime, request, "first"), 0);
    double count = number(field(runtime, request, "count"), 0);
    if (first < 0 || first > 16777216 || count < 0) {
      result = zx_utf8(runtime, "{\"error\":\"request\"}");
    } else {
      if (count > 4096) {
        count = 4096;
      }
      pthread_mutex_lock(&audio->recorder.lock);
      size_t width = audio->recorder.channels * (audio->recorder.bits / 8);
      size_t total = width ? audio->recorder.bytes / width : 0;
      size_t begin = (size_t)first;
      size_t frames = total > begin ? total - begin : 0;
      if (frames > (size_t)count) {
        frames = (size_t)count;
      }
      unsigned bits = audio->recorder.bits;
      unsigned channels = audio->recorder.channels;
      ZxValue items[4096 * 2];
      size_t used = 0;
      for (size_t i = 0; i < frames; i++) {
        const unsigned char *at = audio->recorder.samples + (begin + i) * width;
        for (unsigned c = 0; c < channels; c++) {
          const unsigned char *sample = at + c * (bits / 8);
          int value =
              bits == 8
                  ? sample[0]
                  : (int)(int16_t)((unsigned)sample[0] | ((unsigned)sample[1] << 8));
          items[used++] = zx_number(value);
        }
      }
      pthread_mutex_unlock(&audio->recorder.lock);
      ZxValue list = zx_array(runtime, used ? items : NULL, used);
      ZxValue keys[2] = {zx_utf8(runtime, "frames"), zx_utf8(runtime, "data")};
      ZxValue values[2] = {zx_number((double)frames), list};
      result = audio_wire(runtime, zx_object(runtime, keys, values, 2));
    }
  } else {
    result = zx_utf8(runtime, "{\"error\":\"request\"}");
  }
  pthread_mutex_unlock(&audio->lock);
  return result;
}

static ZxValue load_stream(ZxRuntime *runtime, void *state, ZxValue input) {
  (void)runtime;
  Audio *audio = state;
  Sound *sound =
      streamed_sound(files_reader_clone(files_reader_from_value(input), NULL, 0));
  if (!sound) {
    return zx_void();
  }
  pthread_mutex_lock(&audio->lock);
  if (audio->uploads.next == UINT32_MAX) {
    pthread_mutex_unlock(&audio->lock);
    free_sound(sound);
    return zx_void();
  }
  uint32_t id = sound->resource = ++audio->uploads.next;
  sound->next = audio->sounds;
  audio->sounds = sound;
  pthread_mutex_unlock(&audio->lock);
  return zx_number(id);
}

static void dispose(void *state) {
  Audio *audio = state;
  while (audio->encoders) {
    audio_encoder_destroy(&audio->encoders);
  }
#ifndef __ANDROID__
  while (audio->inputs) {
    vio_close(&audio->inputs);
  }
#endif
  record_stop(audio);
  pthread_mutex_lock(&audio->lock);
  clear_mix(audio);
  audio->closing = 1;
  audio->decoder_closing = 1;
  pthread_cond_signal(&audio->decode_wake);
  pthread_cond_signal(&audio->wake);
  pthread_mutex_unlock(&audio->lock);
  if (audio->decoder_started) {
    pthread_join(audio->decoder, NULL);
  }
  /* The mixer may still be opening the sound server stream, so join whenever
   * the thread exists, then release whatever stream it opened. */
  if (audio->started) {
    pthread_join(audio->thread, NULL);
  }
  if (audio->stream) {
#if defined(__ANDROID__) || defined(_WIN32)
    sink_close(audio->stream);
#else
    pa_simple_drain(audio->stream, NULL);
    pa_simple_free(audio->stream);
#endif
  }
  while (audio->voices) {
    finish(&audio->voices);
  }
  while (audio->sounds) {
    Sound *next = audio->sounds->next;
    free_sound(audio->sounds);
    audio->sounds = next;
  }
  while (audio->effects) {
    EffectBus *next = audio->effects->next;
    free(audio->effects->input);
    free(audio->effects);
    audio->effects = next;
  }
  free(audio->recorder.samples);
  pthread_mutex_destroy(&audio->recorder.lock);
#ifdef __ANDROID__
  zx_java_dispose(audio->microphone_permission);
#endif
  pthread_mutex_destroy(&audio->lock);
  pthread_cond_destroy(&audio->wake);
  pthread_cond_destroy(&audio->decode_wake);
  audio_upload_dispose(&audio->uploads);
  free(audio);
}

void zx_audio_prepare(ZxRuntime *runtime, void *platform) {
  (void)platform;
  Audio *audio = calloc(1, sizeof *audio);
  if (!audio) {
    zx_error("cannot allocate audio state");
  }
  audio->runtime = runtime;
#ifdef __ANDROID__
  audio->microphone_permission =
      zx_java_window_service(platform, "com/ziran/modules/MicrophonePermission");
#endif
  audio->uploads.next = AUDIO_LOAD_ID_MIN - 1;
  audio->doppler = 1;
  audio->master_volume = 1;
  audio->distance_model = DISTANCE_INVERSE_CLAMPED;
  audio->listener_fwd[2] = -1;
  audio->listener_up[1] = 1;
  pthread_mutex_init(&audio->lock, NULL);
  pthread_cond_init(&audio->wake, NULL);
  pthread_cond_init(&audio->decode_wake, NULL);
  pthread_mutex_init(&audio->recorder.lock, NULL);
  zx_register_service(runtime, "audio", call, audio, dispose);
  zx_register_value_service(runtime, "audio", exchange_mix, audio, NULL);
  zx_register_value_service(runtime, "audio-stream", load_stream, audio, NULL);
}
