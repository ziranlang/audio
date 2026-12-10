# Audio source review

Internal source review dated 2026-12-10 at `560eb3b`.

The C client applies the established defaults and constructs voice and sequence
requests using runtime resource indices. The native service validates the sequence
length, uses a mutex for the voice and decoded-sample lists, and chooses the
platform audio sink.

Local checks covered Linux WAV duration and unavailable sink behavior, Lua, eleven
Chromium request and reply cases, and Android provider linkage for both ARM ABIs.

## Open findings

### AUDIO-1 Sequence time conversion can exceed the frame index range

Medium severity. `client.c`, `native.c`.

The client forwards sequence times as numbers. The provider converts start and
duration to size_t frame counts before checking them against the decoded audio
range.

Bound finite time values against the available frame count before converting them to
an integer.

### AUDIO-2 Active voices have a shared runtime cost

Low severity. `native.c`.

Each request has an input and sequence bound. The voice list can grow across
accepted calls, and active voices retain decoded audio while they are in use.

Budget simultaneous play requests from the application.

## Scope limits

Source inspection covers the typed client and local provider glue. Opusfile,
libsamplerate, PulseAudio, AAudio and hardware playback are separate scopes.

[Native service source](https://git.waozi.xyz/ziran/audio/src/commit/560eb3b2fe0e705c2a406e81c665822a8725f330/native.c)
[Typed client source](https://git.waozi.xyz/ziran/audio/src/commit/560eb3b2fe0e705c2a406e81c665822a8725f330/client.c)
