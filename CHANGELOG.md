# Changelog

## [Unreleased]

- Read audio handles and playback options from native ZX records. Verify both
  resource and loaded sound handles, volume, looping and invalid values.

- Use the JSON module's raw-data codec for native and web audio messages.
- Pin `files a339c98d`.

- Pin `files 3e8157f0`.

- Let the mixer sleep when voices pause or queues drain. Restart Android audio callbacks when new samples arrive.
- Keep an empty queue available for refill while another voice plays. Release it on explicit stop.

- Pin Files to the latest committed sibling revision.
