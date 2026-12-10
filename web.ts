interface Resource {
  mime: string;
  bytes: Uint8Array;
}

interface Clip {
  sound: number;
  first: number;
  frames: number;
}

interface Playback {
  op: "play";
  clips: Clip[];
  loop: boolean;
  volume: number;
}

interface Control {
  op: "stop" | "pause" | "resume" | "playing" | "volume" | "stopAll";
  id: number;
  volume: number;
}

type Command =
  | Playback
  | Control
  | { seconds: number }
  | { error: string }
  | { op: "decode"; id: number; bytes: number[] }
  | { op: "loadPoll"; id: number }
  | { op: "unload"; id: number };

type Host = {
  native(name: string): (request: string, lengths: number[]) => Command;
};

interface Voice {
  id: number;
  settings: Playback;
  mixer: GainNode;
  sources: Set<AudioScheduledSourceNode>;
  duration: number;
  started: number;
  offset: number;
  paused: boolean;
}

const rate = 48000;

export async function prepare(host: Host, resources: Resource[]) {
  const sounds: (AudioBuffer | undefined)[] = [];
  const lengths: number[] = Array(resources.length).fill(0);
  const embedded = resources
    .map((resource, index) => ({ resource, index }))
    .filter(
      ({ resource }) => resource.mime === "audio/ogg" || resource.mime === "audio/wav"
    );
  if (embedded.length && typeof OfflineAudioContext === "function") {
    const decoder = new OfflineAudioContext(2, 1, rate);
    for (const { resource, index } of embedded) {
      try {
        const sound = await decoder.decodeAudioData(resource.bytes.slice().buffer);
        if (sound.length > 0) {
          sounds[index] = sound;
          lengths[index] = sound.length;
        }
      } catch {
        // Undecodable resources have zero samples and fail the C sound check.
      }
    }
  }

  let context: AudioContext | undefined;
  let next = 0;
  let closed = false;
  const voices = new Map<number, Voice>();
  const loads = new Map<number, "pending" | "ready" | "failed">();
  const downloaded = new Set<number>();
  const activation = new AbortController();
  const options = { capture: true, signal: activation.signal };

  function unlock(event: Event) {
    if (!event.isTrusted || closed || typeof AudioContext !== "function") {
      return;
    }
    try {
      context ??= new AudioContext();
      void context.resume().then(
        () => activation.abort(),
        () => {}
      );
    } catch {
      // A later trusted event can retry device initialization.
    }
  }

  addEventListener("pointerup", unlock, options);
  addEventListener("keydown", unlock, options);
  addEventListener("click", unlock, options);

  function unload(id: number) {
    loads.delete(id);
    if (!downloaded.delete(id)) {
      return;
    }
    for (const voice of voices.values()) {
      if (voice.settings.clips.some((clip) => clip.sound === id)) {
        release(voice);
      }
    }
    sounds[id] = undefined;
    lengths[id] = 0;
  }

  function decode(id: number, bytes: number[]) {
    loads.set(id, "pending");
    if (typeof OfflineAudioContext !== "function") {
      loads.set(id, "failed");
      return { ok: true };
    }
    try {
      const decoder = new OfflineAudioContext(2, 1, rate);
      void decoder.decodeAudioData(new Uint8Array(bytes).buffer).then(
        (sound) => {
          if (closed || loads.get(id) !== "pending") {
            return;
          }
          let frames = sound.length;
          for (const index of downloaded) {
            frames += lengths[index];
          }
          if (!sound.length || frames * 8 > 256 * 1024 * 1024) {
            loads.set(id, "failed");
            return;
          }
          sounds[id] = sound;
          lengths[id] = sound.length;
          downloaded.add(id);
          loads.set(id, "ready");
        },
        () => {
          if (!closed && loads.get(id) === "pending") {
            loads.set(id, "failed");
          }
        }
      );
    } catch {
      loads.set(id, "failed");
    }
    return { ok: true };
  }

  function clearSources(voice: Voice) {
    for (const node of voice.sources) {
      node.onended = null;
      node.stop();
      node.disconnect();
    }
    voice.sources.clear();
  }

  function release(voice: Voice) {
    clearSources(voice);
    voice.mixer.disconnect();
    voices.delete(voice.id);
  }

  function source(voice: Voice, node: AudioScheduledSourceNode, ended?: () => void) {
    voice.sources.add(node);
    node.connect(voice.mixer);
    node.onended = () => {
      if (voice.sources.delete(node)) {
        node.disconnect();
        ended?.();
      }
    };
  }

  function cycle(voice: Voice, time: number, offset: number, ended: () => void) {
    const output = voice.mixer.context as AudioContext;
    let position = 0;
    for (const clip of voice.settings.clips) {
      const length = clip.frames / rate;
      const buffer = sounds[clip.sound];
      if (buffer !== undefined && position + length > offset) {
        const skip = Math.max(offset - position, 0);
        const node = output.createBufferSource();
        node.buffer = buffer;
        source(voice, node);
        node.start(
          time + Math.max(position - offset, 0),
          clip.first / rate + skip,
          length - skip
        );
      }
      position += length;
    }
    // Keep the voice clock running through pauses between clips and trailing silence.
    const timer = output.createConstantSource();
    timer.offset.value = 0;
    source(voice, timer, ended);
    timer.start(time);
    timer.stop(time + voice.duration - offset);
  }

  function start(voice: Voice) {
    const output = voice.mixer.context as AudioContext;
    voice.started = output.currentTime + 0.005;
    const { clips, loop } = voice.settings;
    if (!loop) {
      cycle(voice, voice.started, voice.offset, () => release(voice));
      return;
    }
    if (clips.length === 1) {
      const clip = clips[0];
      const buffer = sounds[clip.sound];
      if (buffer !== undefined) {
        const node = output.createBufferSource();
        node.buffer = buffer;
        node.loop = true;
        node.loopStart = clip.first / rate;
        node.loopEnd = (clip.first + clip.frames) / rate;
        source(voice, node);
        node.start(voice.started, node.loopStart + voice.offset);
      }
      return;
    }
    let nextCycle = voice.started + voice.duration - voice.offset;
    function queue() {
      // Audio-node events drive replenishment, ahead of the following cycle.
      // If a page was suspended, continue at the correct loop phase.
      const now = output.currentTime;
      let offset = 0;
      if (nextCycle < now) {
        offset = (now - nextCycle) % voice.duration;
        nextCycle = now;
      }
      const startAt = nextCycle;
      nextCycle += voice.duration - offset;
      cycle(voice, startAt, offset, queue);
    }
    cycle(voice, voice.started, voice.offset, queue);
    queue();
  }

  function play(settings: Playback) {
    if (
      context === undefined ||
      context.state === "closed" ||
      next === Number.MAX_SAFE_INTEGER
    ) {
      return { error: "unavailable" };
    }
    const mixer = context.createGain();
    mixer.gain.value = settings.volume;
    mixer.connect(context.destination);
    const voice: Voice = {
      id: ++next,
      settings,
      mixer,
      sources: new Set(),
      duration: settings.clips.reduce((frames, clip) => frames + clip.frames, 0) / rate,
      started: 0,
      offset: 0,
      paused: false
    };
    voices.set(voice.id, voice);
    try {
      start(voice);
      return { id: voice.id };
    } catch {
      release(voice);
      return { error: "unavailable" };
    }
  }

  function control(command: Control) {
    const voice = voices.get(command.id);
    switch (command.op) {
      case "stopAll":
        for (const active of voices.values()) {
          release(active);
        }
        break;
      case "stop":
        if (voice !== undefined) {
          release(voice);
        }
        break;
      case "playing":
        return { playing: voice !== undefined };
      case "volume":
        if (voice !== undefined) {
          voice.mixer.gain.value = command.volume;
        }
        break;
      case "pause":
        if (voice !== undefined && !voice.paused) {
          voice.offset += Math.max(voice.mixer.context.currentTime - voice.started, 0);
          if (voice.settings.loop) {
            voice.offset %= voice.duration;
          } else if (voice.offset >= voice.duration) {
            release(voice);
            break;
          }
          voice.paused = true;
          clearSources(voice);
        }
        break;
      case "resume":
        if (voice !== undefined && voice.paused) {
          voice.paused = false;
          start(voice);
        }
        break;
    }
    return {};
  }

  return {
    call(request: string): string | undefined {
      if (closed) {
        return undefined;
      }
      const command = host.native("audio.webCommand")(request, lengths);
      if (!("op" in command)) {
        return JSON.stringify(command);
      }
      if (command.op === "decode") {
        return JSON.stringify(decode(command.id, command.bytes));
      }
      if (command.op === "loadPoll") {
        const state = loads.get(command.id);
        if (state === "pending") {
          return JSON.stringify({ pending: true });
        }
        loads.delete(command.id);
        return JSON.stringify(
          state === "ready" ? { sound: command.id } : { error: "decode" }
        );
      }
      if (command.op === "unload") {
        unload(command.id);
        return "{}";
      }
      return JSON.stringify(command.op === "play" ? play(command) : control(command));
    },
    dispose() {
      closed = true;
      activation.abort();
      for (const voice of voices.values()) {
        release(voice);
      }
      sounds.length = 0;
      loads.clear();
      downloaded.clear();
      if (context !== undefined) {
        void context.close();
        context = undefined;
      }
    }
  };
}
