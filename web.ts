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
  | { op: "prepare"; sounds: number[]; duration: boolean }
  | { op: "decode"; id: number; size: number }
  | { op: "loadPoll"; id: number }
  | { op: "unload"; id: number };

type Host = {
  native(
    name: "audio.webReadUpload"
  ): (id: number, offset: number) => string | undefined;
  native(
    name: "audio.webCommand"
  ): (
    request: string,
    lengths: number[],
    uploadLengths: Record<number, number>
  ) => Command;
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
  streamed: boolean;
  media?: { element: HTMLAudioElement; first: number; close: () => void };
}

interface PendingVoice {
  paused: boolean;
  volume?: number;
}

const rate = 48000;
const decodedBudget = 256 * 1024 * 1024;
const streamLimit = 128 * 1024 * 1024;

export async function prepare(host: Host, resources: Resource[]) {
  const sounds = new Map<number, AudioBuffer>();
  const streams = new Map<number, { size: number; url?: string; close?: () => void }>();
  const lengths: number[] = [];
  const uploadLengths: Record<number, number> = {};
  const preparing = new Map<number, Promise<void>>();
  const pending = new Map<number, PendingVoice>();
  const embeddedCount = resources.length;
  let decodedLateBytes = 0;
  let encodedStreamBytes = 0;
  let decoder: OfflineAudioContext | undefined;
  let context: AudioContext | undefined;
  let next = 0;
  let closed = false;
  const voices = new Map<number, Voice>();
  const loads = new Map<number, "pending" | "ready" | "failed">();
  const downloaded = new Set<number>();
  const activation = new AbortController();
  const options = { capture: true, signal: activation.signal };

  function scanResources() {
    for (let index = lengths.length; index < resources.length; index++) {
      const mime = resources[index]?.mime;
      lengths.push(mime === "audio/ogg" || mime === "audio/wav" ? -1 : 0);
    }
  }

  async function decodeBytes(bytes: Uint8Array): Promise<AudioBuffer | undefined> {
    try {
      decoder ??= new OfflineAudioContext(2, 1, rate);
      const sound = await decoder.decodeAudioData(bytes.slice().buffer);
      return sound.length > 0 ? sound : undefined;
    } catch {
      return undefined;
    }
  }

  function prepareSound(index: number): Promise<void> | undefined {
    const active = preparing.get(index);
    if (active !== undefined || lengths[index] !== -1) {
      return active;
    }
    const task = decodeBytes(resources[index].bytes).then((sound) => {
      preparing.delete(index);
      if (closed) {
        return;
      }
      lengths[index] = 0;
      if (sound === undefined) {
        return;
      }
      if (index >= embeddedCount) {
        const size =
          sound.length * sound.numberOfChannels * Float32Array.BYTES_PER_ELEMENT;
        if (decodedLateBytes + size > decodedBudget) {
          return;
        }
        decodedLateBytes += size;
      }
      sounds.set(index, sound);
      lengths[index] = sound.length;
    });
    preparing.set(index, task);
    return task;
  }

  scanResources();
  for (let index = 0; index < embeddedCount; index++) {
    if (lengths[index] === -1) {
      await prepareSound(index);
    }
  }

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

  function dropStream(id: number) {
    const stream = streams.get(id);
    if (stream !== undefined) {
      streams.delete(id);
      encodedStreamBytes -= stream.size;
      stream.close?.();
      delete uploadLengths[id];
    }
  }

  function unload(id: number) {
    loads.delete(id);
    for (const voice of voices.values()) {
      if (voice.settings.clips.some((clip) => clip.sound === id)) {
        release(voice);
      }
    }
    dropStream(id);
    if (downloaded.delete(id)) {
      sounds.delete(id);
      delete uploadLengths[id];
    }
  }

  function resetMedia(element: HTMLAudioElement) {
    element.pause();
    element.removeAttribute("src");
    element.load();
  }

  async function stageStream(
    id: number,
    stream: NonNullable<ReturnType<typeof streams.get>>
  ) {
    let directory: FileSystemDirectoryHandle | undefined;
    let name: string | undefined;
    let writer: FileSystemWritableFileStream | undefined;
    let url: string | undefined;
    let probe: HTMLAudioElement | undefined;
    const active = () => !closed && streams.get(id) === stream;
    const cancel = new AbortController();
    const cleanup = () => {
      cancel.abort();
      if (writer !== undefined) {
        void writer.abort().catch(() => {});
      }
      if (url !== undefined) {
        URL.revokeObjectURL(url);
      }
      if (directory !== undefined && name !== undefined) {
        void directory.removeEntry(name).catch(() => {});
      }
    };
    stream.close = cleanup;
    try {
      const root = await navigator.storage.getDirectory();
      if (!active()) {
        return;
      }
      directory = await root.getDirectoryHandle("ziran-audio", { create: true });
      name = crypto.randomUUID();
      const handle = await directory.getFileHandle(name, { create: true });
      writer = await handle.createWritable();
      const read = host.native("audio.webReadUpload");
      for (let offset = 0; offset < stream.size;) {
        if (!active()) {
          return;
        }
        const chunk = read(id, offset);
        if (!chunk || chunk.length > stream.size - offset) {
          throw Error("audio file changed while opening");
        }
        const bytes = new Uint8Array(chunk.length);
        for (let i = 0; i < bytes.length; i++) {
          bytes[i] = chunk.charCodeAt(i);
        }
        await writer.write(bytes);
        offset += bytes.length;
      }
      await writer.close();
      writer = undefined;
      const file = await handle.getFile();
      if (!active()) {
        return;
      }
      if (file.size !== stream.size) {
        throw Error("incomplete audio file");
      }
      url = URL.createObjectURL(file);
      probe = new Audio();
      const media = probe;
      media.preload = "metadata";
      const seconds = await new Promise<number>((resolve, reject) => {
        const options = { once: true, signal: cancel.signal };
        media.addEventListener(
          "loadedmetadata",
          () => resolve(media.duration),
          options
        );
        media.addEventListener(
          "error",
          () => reject(Error("unsupported audio")),
          options
        );
        cancel.signal.addEventListener("abort", () => reject(Error("cancelled")), {
          once: true
        });
        media.src = url!;
      });
      const frames = Math.floor(seconds * rate);
      if (
        !active() ||
        !Number.isSafeInteger(frames) ||
        frames < 1 ||
        frames > 0xffffffff
      ) {
        throw Error("invalid audio duration");
      }
      stream.url = url;
      uploadLengths[id] = frames;
      loads.set(id, "ready");
    } catch {
      if (active()) {
        validate(JSON.stringify({ op: "unload", id }));
        dropStream(id);
        loads.set(id, "failed");
      }
    } finally {
      if (probe !== undefined) {
        resetMedia(probe);
      }
      if (stream.url === undefined) {
        cleanup();
      }
    }
  }

  function decode(id: number, size: number) {
    const read = host.native("audio.webReadUpload");
    const bytes = new Uint8Array(size);
    for (let offset = 0; offset < size;) {
      const chunk = read(id, offset);
      if (!chunk || chunk.length > size - offset) {
        return { error: "decode" };
      }
      for (let i = 0; i < chunk.length; i++) {
        bytes[offset + i] = chunk.charCodeAt(i);
      }
      offset += chunk.length;
    }
    loads.set(id, "pending");
    void decodeBytes(bytes).then((sound) => {
      if (closed || loads.get(id) !== "pending") {
        return;
      }
      let frames = sound?.length ?? 0;
      for (const index of downloaded) {
        frames += uploadLengths[index];
      }
      if (sound === undefined || frames * 8 > decodedBudget) {
        loads.set(id, "failed");
        return;
      }
      sounds.set(id, sound);
      uploadLengths[id] = sound.length;
      downloaded.add(id);
      loads.set(id, "ready");
    });
    return { ok: true };
  }

  function clearSources(voice: Voice) {
    voice.media?.close();
    voice.media = undefined;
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
      const buffer = sounds.get(clip.sound);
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

  function streamClip(voice: Voice) {
    const output = voice.mixer.context as AudioContext;
    let position = 0;
    for (const clip of voice.settings.clips) {
      const length = clip.frames / rate;
      const end = position + length;
      if (end - voice.offset < 0.5 / rate) {
        position = end;
        continue;
      }
      const skip = Math.max(voice.offset - position, 0);
      const advance = () => {
        clearSources(voice);
        voice.offset = end;
        if (voice.duration - end < 0.5 / rate) {
          if (!voice.settings.loop) {
            release(voice);
            return;
          }
          voice.offset = 0;
        }
        streamClip(voice);
      };
      voice.started = output.currentTime;
      const from = clip.first / rate + skip;
      const stream = streams.get(clip.sound);
      if (stream?.url !== undefined) {
        const element = new Audio(stream.url);
        const node = output.createMediaElementSource(element);
        node.connect(voice.mixer);
        const finish = (clip.first + clip.frames) / rate;
        const wholeTrack =
          clip.first === 0 && clip.frames === uploadLengths[clip.sound];
        const loop =
          voice.settings.loop && voice.settings.clips.length === 1 && wholeTrack;
        element.loop = loop;
        element.onended = advance;
        element.onerror = () => release(voice);
        element.currentTime = from;
        const timer = wholeTrack
          ? undefined
          : setInterval(() => {
              if (element.currentTime >= finish) {
                advance();
              }
            }, 20);
        const media = {
          element,
          first: from,
          close() {
            clearInterval(timer);
            element.onended = null;
            element.onerror = null;
            resetMedia(element);
            node.disconnect();
          }
        };
        voice.media = media;
        void element.play().catch(() => {
          if (voice.media === media) {
            release(voice);
          }
        });
      } else {
        const buffer = sounds.get(clip.sound);
        if (buffer !== undefined) {
          const node = output.createBufferSource();
          node.buffer = buffer;
          source(voice, node, advance);
          node.start(voice.started, from, length - skip);
        } else {
          const timer = output.createConstantSource();
          timer.offset.value = 0;
          source(voice, timer, advance);
          timer.start(voice.started);
          timer.stop(voice.started + length - skip);
        }
      }
      return;
    }
    release(voice);
  }

  function start(voice: Voice) {
    if (voice.streamed) {
      streamClip(voice);
      return;
    }
    const output = voice.mixer.context as AudioContext;
    voice.started = output.currentTime + 0.005;
    const { clips, loop } = voice.settings;
    if (!loop) {
      cycle(voice, voice.started, voice.offset, () => release(voice));
      return;
    }
    if (clips.length === 1) {
      const clip = clips[0];
      const buffer = sounds.get(clip.sound);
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

  function play(settings: Playback, id: number, paused = false) {
    if (context === undefined || context.state === "closed") {
      return { error: "unavailable" };
    }
    const mixer = context.createGain();
    mixer.gain.value = settings.volume;
    mixer.connect(context.destination);
    const voice: Voice = {
      id,
      settings,
      mixer,
      sources: new Set(),
      duration: settings.clips.reduce((frames, clip) => frames + clip.frames, 0) / rate,
      started: 0,
      offset: 0,
      paused,
      streamed: settings.clips.some((clip) => streams.has(clip.sound))
    };
    voices.set(voice.id, voice);
    try {
      if (!paused) {
        start(voice);
      }
      return { id: voice.id };
    } catch {
      release(voice);
      return { error: "unavailable" };
    }
  }

  function control(command: Control) {
    const voice = voices.get(command.id);
    const waiting = pending.get(command.id);
    switch (command.op) {
      case "stopAll":
        pending.clear();
        for (const active of voices.values()) {
          release(active);
        }
        break;
      case "stop":
        pending.delete(command.id);
        if (voice !== undefined) {
          release(voice);
        }
        break;
      case "playing":
        return { playing: voice !== undefined || waiting !== undefined };
      case "volume":
        if (waiting !== undefined) {
          waiting.volume = command.volume;
        }
        if (voice !== undefined) {
          voice.mixer.gain.value = command.volume;
        }
        break;
      case "pause":
        if (waiting !== undefined) {
          waiting.paused = true;
        }
        if (voice !== undefined && !voice.paused) {
          const media = voice.media;
          if (media !== undefined && media.element.loop) {
            voice.offset = media.element.currentTime;
          } else {
            voice.offset += Math.max(
              media !== undefined
                ? media.element.currentTime - media.first
                : voice.mixer.context.currentTime - voice.started,
              0
            );
          }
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
        if (waiting !== undefined) {
          waiting.paused = false;
        }
        if (voice !== undefined && voice.paused) {
          voice.paused = false;
          try {
            start(voice);
          } catch {
            release(voice);
          }
        }
        break;
    }
    return {};
  }

  function validate(request: string): Command {
    return host.native("audio.webCommand")(request, lengths, uploadLengths);
  }

  function playWhenReady(
    request: string,
    command: Extract<Command, { op: "prepare" }>
  ) {
    if (
      !command.duration &&
      (context === undefined || next === Number.MAX_SAFE_INTEGER)
    ) {
      return { error: "unavailable" };
    }
    const soundsReady = command.sounds.map(prepareSound);
    if (command.duration) {
      return { error: "sound" };
    }
    const id = ++next;
    const voice: PendingVoice = { paused: false };
    pending.set(id, voice);
    void Promise.all(soundsReady).then(() => {
      if (!pending.delete(id)) {
        return;
      }
      const ready = validate(request);
      if ("op" in ready && ready.op === "play") {
        ready.volume = voice.volume ?? ready.volume;
        play(ready, id, voice.paused);
      }
    });
    return { id };
  }

  return {
    callValue(request: unknown): boolean {
      if (closed || request === null || typeof request !== "object") {
        return false;
      }
      const { id, size } = request as { id: number; size: number };
      if (
        !Number.isInteger(id) ||
        id < 0x80000000 ||
        id > 0xffffffff ||
        !Number.isInteger(size) ||
        size < 1 ||
        size > streamLimit ||
        encodedStreamBytes + size > decodedBudget ||
        loads.has(id) ||
        streams.has(id) ||
        typeof navigator.storage?.getDirectory !== "function"
      ) {
        return false;
      }
      const stream = { size };
      streams.set(id, stream);
      encodedStreamBytes += size;
      loads.set(id, "pending");
      void stageStream(id, stream);
      return true;
    },
    call(request: string): string | undefined {
      if (closed) {
        return undefined;
      }
      scanResources();
      const command = validate(request);
      if (!("op" in command)) {
        return JSON.stringify(command);
      }
      if (command.op === "decode") {
        return JSON.stringify(decode(command.id, command.size));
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
      if (command.op === "prepare") {
        return JSON.stringify(playWhenReady(request, command));
      }
      if (command.op === "play") {
        return JSON.stringify(
          next < Number.MAX_SAFE_INTEGER
            ? play(command, ++next)
            : { error: "unavailable" }
        );
      }
      return JSON.stringify(control(command));
    },
    dispose() {
      closed = true;
      activation.abort();
      for (const voice of voices.values()) {
        release(voice);
      }
      sounds.clear();
      preparing.clear();
      pending.clear();
      loads.clear();
      downloaded.clear();
      for (const id of streams.keys()) {
        dropStream(id);
      }
      if (context !== undefined) {
        void context.close();
        context = undefined;
      }
    }
  };
}
