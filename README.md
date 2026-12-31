# Audio

C99 programs include `<opus/opus.h>` for `opus_encoder_create`,
`opus_encode_float` and `opus_encoder_destroy`. The audio value service owns
one libopus encoder per handle and releases remaining handles at shutdown.
It accepts interleaved float PCM and returns raw Opus packets without opening
an audio device. The existing opusfile decoder reads Ogg streams and cannot
encode. The native provider links Xiph libopus directly (1.5.2, BSD-3-Clause)
for prediction, packet generation and codec errors. Web has no encoder provider.

Run `sh tests/opus.sh` here to compare a saved ZX client with Linux libopus.

C99 `<sndfile.h>` exposes `sf_open_virtual` in `SFM_READ` mode and `sf_close`
for metadata queries. See `tests/virtual-input.c`. Linux and Windows reuse the
stream provider’s libsndfile dependency (tested with 1.2.2, LGPL-2.1-or-later).
The decoder requests original bytes through synchronous C99 callbacks during
open. No mixer or output device is needed. The returned handle owns the decoder
until close. Android and web lack this provider. Sample reads and writes are
outside this API subset.

`recordingState()` in `ziran/audio/recorder` reads the current stream status
and sample count without requesting permission or starting a recording.

`ziran/audio/recorder` exports `record()` for a bounded microphone clip: mono
16 kHz signed 16-bit PCM, at most 60 seconds. Poll `state()` while browser or
Android microphone permission is pending. `finish()` closes capture while
retaining samples; `read(first, count)` returns up to 4096 samples. `cancel()`
closes capture and discards the buffer. One recording belongs to the audio
service at a time. Linux uses PulseAudio, Android uses AAudio (API 26+), Windows
uses waveIn, and browsers use their microphone and Web Audio APIs. Android hosts
must declare `android.permission.RECORD_AUDIO`; the module requests it on first
use. Browser capture requires a secure origin and a user interaction.

Sound playback. Import an Opus (`.opus`), Ogg Vorbis (`.ogg`), or WAV (`.wav`)
file and play it:

```ts
import { play, stop } from "../../modules/audio/audio";
import chime from "./chime.opus";

const voice = play(chime, { volume: 0.8 });
stop(voice);
```

`play` starts a new voice and returns its number (0 when the sound cannot
play). `playSequence` plays parts one after another as a single voice: ranges
of sounds (`{ sound, start, duration }` in seconds) and pauses
(`{ silence }`), as narration composed from recorded clips needs. Voices mix together; `stop`, `stopAll`, `pause`, `resume`, `isPlaying` and `setVolume`
control them, `loop: true` repeats a sound until stopped, and `duration`
returns a sound's length in seconds.

Downloaded Opus, Vorbis, WAV, MP2 and MP3 bytes use `load(bytes)`. Its `poll()` returns
`{ state: "pending" }`, `{ state: "ready", sound }` or `{ state: "failed" }`.
The ready sound works with `play`, `playSequence` and `duration`. Call
`release(sound)` when finished; this also stops voices using that sound.
`cancel()` cancels a pending load or releases its completed sound. A load accepts
up to 16 MiB of encoded bytes. MP2 and MP3 decode while they play; other formats
decode in full on load. Native apps use one background decoder, separate from
the mixer, with at most four upload slots. Downloaded
sounds remain allocated until released and share the 256 MiB decoded cache
limit. Invalid input, decoding failure or exhausted capacity returns `failed`.

Use `loadStream(reader)` with a private Files workspace reader for longer
recordings. It accepts WAV, MP2, MP3, FLAC, Ogg Vorbis and Ogg Opus files up to
128 MiB. The service keeps its own reader, so callers may close theirs as soon
as `loadStream` returns. Linux and Android decode into bounded mixer blocks.
The browser stages the file in origin-private storage in chunks and plays it
through a media element connected to the same Web Audio mixer. Browser
playback needs origin-private storage and support for the file's codec.

The Ziran compiler stores imported sounds as `audio/ogg` or `audio/wav`
resources. On Linux the `audio` service decodes each sound once (Ogg Opus with
opusfile; mono and stereo Ogg Vorbis with libvorbisfile; 8/16/24/32-bit PCM or
float WAV). Vorbis streams in one file must share a sample rate. The decoder
converts to 48 kHz with libsamplerate's best sinc converter, keeps up to 256 MiB of decoded sound,
mixes all voices in its own thread and writes 48 kHz stereo to PulseAudio
(PipeWire's PulseAudio server works). The output opens on the first sound, so
silent programs never connect to the sound server. When the program ends, its
sounds stop.

Build requirements on Linux: `libopus-dev`, `libopusfile-dev`, `libvorbis-dev`,
`libsamplerate0-dev`, `libpulse-dev` and `libsndfile1-dev` (Debian).

C99 integrations can include `pcm-client.h` to call the same `audio` service.
`zx_audio_pcm_begin(frames)` allocates a stable, zeroed stereo 48 kHz float
buffer; `zx_audio_pcm_write(id, firstFrame, samples, frames)` overwrites a range
without changing its length or untouched tail. `zx_audio_pcm_create` combines
allocation and upload. Each wire chunk contains at most 1024 frames. PCM buffers
share the 256 MiB decoded budget and remain allocated until `unload` with their
ID. Multiple playback voices can share one buffer. Writes retain other voice
cursors; browser sources restart at their current positions to acquire the new
contents. Invalid sizes, ranges and nonfinite samples return an error.

Include `mix-client.h` for mixer-only clients. The full `pcm-client.h` also exposes this API.

With the device open, `zx_audio_mix_begin(callback)` registers one application
callback for the combined voices and effect returns before master volume and
clipping. It receives writable interleaved stereo floats at 48 kHz and a frame
count, even when the input is silent. Call `zx_audio_mix_end()` before closing
the device. On Linux, call `zx_audio_mix_pump()` regularly on the application
thread. The mixer queues four 480-frame blocks, adding 40 ms of latency. It
starts with four silent blocks. A missed deadline or rejected block stops
output. The next pump or detach reports the failure by returning zero. Close
and reopen the device to recover. In the browser, yield to the event loop so
Web Audio can dispatch 1024-frame blocks on the application thread. Invalid
callback output disconnects the processor and raises an error.

`zx_audio_request` accepts a value object with an `op` field and returns the
service result. `deviceOpen`, `deviceReady` and `deviceClose` control the real
output; closing stops voices and permits reopening. Browser readiness means a
running AudioContext and may remain false until a trusted interaction.
`masterVolume` accepts `volume` from 0 to 4; `masterState` returns it.
`play` and `voiceState` accept `rate`, `leftGain` and `rightGain`, with channel
gains defaulting to 1. Each gain ranges from 0 to 4; the caller supplies its
panning law. `play` also accepts `paused` for configuring a voice before sound
starts. Existing `pause`, `resume`, `seek`, `tell`, `queue` and `unload` operations
use these same voices and IDs.
`voiceInfo` takes a voice `id` and reports its current `volume`, `rate`,
`leftGain` and `rightGain` controls from the native mixer or browser audio graph.
A missing or released voice returns `error: "voice"`.
Queued voices report cumulative consumed frames through `tell`, including clips
discarded after a queue append. Seeking starts a new cursor within the retained
queue on both native and browser output.

Android uses the same decoder and mixer with AAudio output. The browser decodes
the imported resources with Web Audio before starting the runtime, and schedules
the validated clip ranges through its Web Audio graph. The browser opens its
audio context on a trusted pointer or keyboard event. A play request before
that event returns 0. Imported sound duration queries work before activation.
Sounds opened by the assets service decode on first use. A playback request
returns a voice that uses the usual controls while its clips decode. The first
duration query starts decoding a newly opened sound, and returns 0 until its
duration is known. Downloaded sounds decode asynchronously and use the same
activation and playback controls.

The previous Ziran package that lived in this repository (`.zi` Opus
encoding/decoding, resampling and an `audio` command) remains in the history
before the Ziran module.
