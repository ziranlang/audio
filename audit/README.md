# Audio source review

Internal source review dated 2026-12-10 at `2622156`.

The C client builds requests with ZX resource indices. Both native playback and
the browser C provider check clip ranges in 48 kHz frames, clamp volume and
bound the number of parts per sequence. Linux and Android mix voices in a
separate thread. The browser decodes imported resource bytes with Web Audio
and schedules the C-validated ranges in its audio graph. Playback requires a
trusted interaction to open the browser output.

Local verification exercised Linux WAV and Opus decoding, unavailable sink
handling, the shared frame conversion with undefined-behavior and cast
sanitizers, and live Chromium output measured through an analyser connected to
the application's audio graph. The Chromium test covered both formats, volume,
pause/resume, looping, silence, stopping, and natural completion. The unsigned
Android APK linked the C audio provider for both ARM ABIs.

## Findings

### AUDIO-1 Sequence frame conversion now clamps before casting

Fixed. `native.c`, `protocol.h`, `web.c`.

The shared helper bounds the floating-point frame count against the decoded
range before converting it to a frame index. A finite input such as `1e100`
therefore stays within the selected sound on both providers.

### AUDIO-2 Simultaneous voices retain playback resources

Low severity. `native.c`, `web.ts`.

The C request and sequence bounds apply to each voice. Applications can still
start an unbounded number of concurrent voices, each retaining clips and, in
the browser, scheduled audio nodes. A provider-wide voice budget remains open.

### AUDIO-3 Web playback retains predecoded imported resources

Low severity. `web.ts`.

Before startup, the browser prepares all embedded audio so the existing
synchronous duration API can return an exact value. Large audio libraries can
increase startup time and retain substantially more memory than their encoded
ZX bytes until the page closes. Measure and budget decoded storage for audio
heavy apps. A shared bounded cache that preserves the duration API remains open.

## Scope limits

Inspection covers the typed client, C request validation, and local platform
adapters. The audio decoding libraries, browser media implementation, output
services, and physical speakers are outside this review.

[Reviewed native playback](https://git.waozi.xyz/ziran/audio/src/commit/262215687f8cda1297f185f34bac2cc7159974a8/native.c) · [Reviewed browser adapter](https://git.waozi.xyz/ziran/audio/src/commit/262215687f8cda1297f185f34bac2cc7159974a8/web.ts) · [W3C Web Audio API](https://www.w3.org/TR/webaudio/)

The manifest follow-up at `99a5c711cdb3` verified the description edit.
All other manifest fields and reviewed source fingerprints matched.

The native Vorbis follow-up at `27a4f57c6682` records bounded adapter review,
Linux sanitizer runs with original music, and decoder linking for three Android
ABIs. The original source fingerprints still describe the earlier broader review.

The bounded download follow-up at `752908620508` checked the input
snapshot, per-poll transfer limits and upload cleanup on Linux. Chromium
decoded and played all three verified original Practice tracks, including
pause, resume, replacement and playback after reload.

The file-stream follow-up reviewed reader ownership, sequential browser
transfers, frame bounds and cleanup. Linux uses a verified regular-file reader.
Android passes an owned descriptor to the media extractor. The browser receives
bounded chunks and keeps the encoded recording in origin-private storage.
Both native decoders produced PCM for WAV, MP3, FLAC, Ogg Vorbis and Ogg Opus.
Chromium produced measurable output for the same set and removed the staged
files on release. An isolated Linux PipeWire sink captured an original Practice
track, silence during pause, and resumed output. The Android APK linked the
NDK media provider for arm64 and x86-64. Decoder internals, device speakers,
and recovery of origin-private files after a browser crash remain outside this
follow-up. The earlier voice-budget finding remains open.
