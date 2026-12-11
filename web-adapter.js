const rate = 48000;

export function prepare(host, resources) {
  const buffers = new Map();
  const streams = new Map();
  const graphs = new Map();
  const activation = new AbortController();
  let decoder, context, readUpload, decoded, notify, command, stage;
  let closed = false;

  async function decode(id, bytes, late) {
    let buffer;
    try {
      decoder ??= new OfflineAudioContext(2, 1, rate);
      buffer = await decoder.decodeAudioData(bytes.slice().buffer);
    } catch {
      // The broker records decode failure in the same callback as success.
    }
    if (closed) {
      return;
    }
    if (decoded(id, buffer?.length ?? 0, buffer?.numberOfChannels ?? 0)) {
      buffers.set(id, buffer);
    }
    if (late) {
      queueMicrotask(() => {
        if (!closed) {
          notify(effect, "flush");
        }
      });
    }
  }

  function uploadBytes(id, size) {
    const bytes = new Uint8Array(size);
    for (let offset = 0; offset < size;) {
      const chunk = readUpload(id, offset);
      if (!chunk || chunk.length > size - offset) {
        return undefined;
      }
      for (let i = 0; i < chunk.length; i++) {
        bytes[offset + i] = chunk.charCodeAt(i);
      }
      offset += chunk.length;
    }
    return bytes;
  }

  function unlock(event) {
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

  function resetMedia(element) {
    element.pause();
    element.removeAttribute("src");
    element.load();
  }

  function dropStream(id) {
    const stream = streams.get(id);
    streams.delete(id);
    stream?.close();
  }

  async function stageFile(id, size, stream) {
    let directory, name, writer, url, probe;
    const cancel = new AbortController();
    const active = () => !closed && streams.get(id) === stream;
    const cleanup = () => {
      cancel.abort();
      if (writer) {
        void writer.abort().catch(() => {});
      }
      if (url) {
        URL.revokeObjectURL(url);
      }
      if (directory && name) {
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
      for (let offset = 0; offset < size;) {
        if (!active()) {
          return;
        }
        const chunk = readUpload(id, offset);
        if (!chunk || chunk.length > size - offset) {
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
      if (file.size !== size) {
        throw Error("incomplete audio file");
      }

      url = URL.createObjectURL(file);
      const media = (probe = new Audio());
      media.preload = "metadata";
      const seconds = await new Promise((resolve, reject) => {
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
        media.src = url;
      });
      if (active() && notify(effect, "stream", id, seconds)) {
        stream.url = url;
      }
    } catch {
      if (active()) {
        notify(effect, "stream", id, 0);
      }
    } finally {
      if (probe) {
        resetMedia(probe);
      }
      if (!stream.url) {
        if (active()) {
          streams.delete(id);
        }
        cleanup();
      }
    }
  }

  function clear(graph) {
    graph.media?.close();
    graph.media = undefined;
    for (const node of graph.sources) {
      node.onended = null;
      node.stop();
      node.disconnect();
    }
    graph.sources.clear();
  }

  function release(id) {
    const graph = graphs.get(id);
    graphs.delete(id);
    if (graph) {
      clear(graph);
      graph.gain.disconnect();
    }
  }

  function source(graph, node, ended) {
    node.connect(graph.gain);
    graph.sources.add(node);
    node.onended = () => {
      if (graph.sources.delete(node)) {
        node.disconnect();
        ended?.();
      }
    };
  }

  function ended(id, generation, failed) {
    if (!closed) {
      notify(effect, "ended", id, generation, failed);
    }
  }

  function bufferSource(
    graph,
    id,
    generation,
    sound,
    time,
    offset,
    duration,
    finish,
    loopStart
  ) {
    const node = context.createBufferSource();
    node.buffer = buffers.get(sound);
    if (!node.buffer) {
      return true;
    }
    if (loopStart >= 0) {
      node.loop = true;
      node.loopStart = loopStart;
      node.loopEnd = duration;
    }
    source(graph, node, finish ? () => ended(id, generation, false) : undefined);
    if (node.loop) {
      node.start(time, offset);
    } else {
      node.start(time, offset, duration);
    }
    return true;
  }

  function mediaSource(graph, id, generation, sound, from, finish, loop) {
    const element = new Audio(streams.get(sound).url);
    const node = context.createMediaElementSource(element);
    node.connect(graph.gain);
    const advance = () => ended(id, generation, false);
    element.loop = Boolean(loop);
    element.onended = advance;
    element.onerror = () => ended(id, generation, true);
    element.currentTime = from;
    const timer =
      finish < 0
        ? undefined
        : setInterval(() => {
            if (element.currentTime >= finish) {
              advance();
            }
          }, 20);
    const media = {
      element,
      close() {
        clearInterval(timer);
        element.onended = null;
        element.onerror = null;
        resetMedia(element);
        node.disconnect();
      }
    };
    graph.media = media;
    void element.play().catch(() => {
      if (graph.media === media) {
        ended(id, generation, true);
      }
    });
    return true;
  }

  function effect(op, id, ...args) {
    const graph = graphs.get(id);
    try {
      switch (op) {
        case "resourceMime":
          return resources[id]?.mime;
        case "decodeResource":
          void decode(id, resources[id]?.bytes, true);
          return true;
        case "decodeUpload": {
          const bytes = uploadBytes(id, args[0]);
          if (!bytes) {
            return false;
          }
          void decode(id, bytes, false);
          return true;
        }
        case "stage": {
          if (typeof navigator.storage?.getDirectory !== "function") {
            return false;
          }
          const stream = {};
          streams.set(id, stream);
          void stageFile(id, args[0], stream);
          return true;
        }
        case "dropBuffer":
          return buffers.delete(id);
        case "dropStream":
          dropStream(id);
          return true;
        case "device":
          return context !== undefined;
        case "clock":
          return context.currentTime;
        case "mediaTime":
          return graph.media.element.currentTime;
        case "voice": {
          if (!context || context.state === "closed") {
            return false;
          }
          const gain = context.createGain();
          gain.gain.value = args[0];
          gain.connect(context.destination);
          graphs.set(id, { gain, sources: new Set() });
          return true;
        }
        case "release":
          release(id);
          return true;
        case "clear":
          clear(graph);
          return true;
        case "volume":
          graph.gain.gain.value = args[0];
          return true;
        case "buffer":
          return bufferSource(graph, id, ...args);
        case "media":
          return mediaSource(graph, id, ...args);
        case "timer": {
          const [generation, time, stop] = args;
          const node = context.createConstantSource();
          node.offset.value = 0;
          source(graph, node, () => ended(id, generation, false));
          node.start(time);
          node.stop(stop);
          return true;
        }
      }
    } catch {
      return false;
    }
    return false;
  }

  return {
    async start() {
      readUpload = host.native("audio.webReadUpload");
      decoded = host.native("audio.webDecoded");
      notify = host.native("audio.webNotify");
      command = host.native("audio.webCommand");
      stage = host.native("audio.webStage");
      const embedded = host.native("audio.webWarm")(effect, resources.length);
      for (const id of embedded) {
        if (closed) {
          return;
        }
        await decode(id, resources[id].bytes, false);
      }
      const options = { capture: true, signal: activation.signal };
      addEventListener("pointerup", unlock, options);
      addEventListener("keydown", unlock, options);
      addEventListener("click", unlock, options);
    },
    call(request) {
      return command?.(effect, resources.length, request);
    },
    callValue(request) {
      return stage?.(effect, request) ?? false;
    },
    dispose() {
      if (closed) {
        return;
      }
      closed = true;
      activation.abort();
      notify?.(effect, "dispose");
      for (const id of graphs.keys()) {
        release(id);
      }
      for (const id of streams.keys()) {
        dropStream(id);
      }
      buffers.clear();
      if (context) {
        void context.close();
      }
    }
  };
}
