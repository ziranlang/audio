# Changelog

## [Unreleased]

- Linux accepts a mix callback immediately after opening audio while the sound server connects.
- C99 programs can encode float PCM into Opus packets without opening an audio device.
- C99 programs can inspect virtual audio inputs with libsndfile callbacks without opening a playback device.
- Programs can upload sound files as text with one byte per unit instead of long number lists, which keeps the picture smooth while music loads.
- Loaded MP2 and MP3 music plays while it decodes, so a long track needs little memory. File streams accept MP2 too.
- Queueing several sounds no longer frees one of them when the sound cache is full.
- The sound server connects beside the page, so the first sound no longer waits for it.

- Android apps carry the best resampling table in 0.1 MB instead of 1.4 MB, with
  the same values and sound.
- Let C99 mixer clients use audio without linking the JSON request helpers.
- Report volume and duration correctly on systems with a decimal comma.
- Import `ziran/files` by package name, so apps with locked packages and no
  local links build.
- Fix Android 9 playing only the first sound of a process. The stream callback
  no longer returns STOP, which that release disables for good; the mixer stops
  an idle stream once it has drained and starts it for the next sound.

- Read audio handles and playback options from native ZX records. Verify both
  resource and loaded sound handles, volume, looping and invalid values.

- Use the JSON module's raw-data codec for native and web audio messages.
- Pin `files a339c98d`.

- Pin `files 3e8157f0`.

- Let the mixer sleep when voices pause or queues drain. Restart Android audio callbacks when new samples arrive.
- Keep an empty queue available for refill while another voice plays. Release it on explicit stop.

- Pin Files to the latest committed sibling revision.
