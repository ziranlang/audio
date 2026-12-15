const rate = 48000;

export function prepare(host, resources) {
  const buffers = new Map();
  const streams = new Map();
  const graphs = new Map();
  let activation = new AbortController();
  let decoder, context, readUpload, decoded, notify, command, stage;
  let master,
    masterVolume = 1;
  let closed = false;
  let deviceClosed = false;

  // Keep this node ahead of master gain. All voices and effect returns feed
  // the same input, including voices that started before registration.
  let mixInput, processor;
  let mixFailed = false;
  function stopProcessing() {
    if (processor) {
      processor.onaudioprocess = null;
      mixInput.disconnect(processor);
      processor.disconnect();
      processor = undefined;
      if (!mixFailed) {
        mixInput.connect(master);
      }
    }
  }

  function startProcessing(callback) {
    if (
      closed ||
      !context ||
      context.state !== "running" ||
      mixFailed ||
      processor ||
      typeof callback !== "function"
    ) {
      return;
    }
    const input = outputNode();
    // ZX callbacks run on the same thread as the application. Never copy
    // function state to a worklet or forward an unprocessed block.
    const node = context.createScriptProcessor(1024, 2, 2);
    node.onaudioprocess = ({ inputBuffer, outputBuffer }) => {
      if (processor !== node) {
        return;
      }
      const left = inputBuffer.getChannelData(0);
      const right = inputBuffer.getChannelData(1);
      const block = [0];
      for (let i = 0; i < left.length; i++) {
        block.push(left[i], right[i]);
      }
      let samples;
      try {
        samples = callback(block);
        if (samples !== block || samples.length !== 1 + 2 * left.length) {
          throw Error("Invalid mixed audio callback output");
        }
        for (let i = 1; i < samples.length; i++) {
          if (
            !Object.hasOwn(samples, i) ||
            !Number.isFinite(samples[i]) ||
            !Number.isFinite(Math.fround(samples[i]))
          ) {
            throw Error("Invalid mixed audio sample");
          }
        }
      } catch (error) {
        mixFailed = true;
        stopProcessing();
        input.disconnect();
        throw error;
      }
      const outLeft = outputBuffer.getChannelData(0);
      const outRight = outputBuffer.getChannelData(1);
      for (let i = 0; i < left.length; i++) {
        outLeft[i] = samples[1 + 2 * i];
        outRight[i] = samples[2 + 2 * i];
      }
    };
    input.disconnect(master);
    input.connect(node);
    node.connect(master);
    processor = node;
    return 2;
  }

  function outputNode() {
    if (!master) {
      master = context.createGain();
      master.gain.value = masterVolume;
      master.connect(context.destination);
      mixInput = context.createGain();
      mixInput.connect(master);
    }
    return mixInput;
  }

  function armActivation() {
    activation.abort();
    activation = new AbortController();
    const options = { capture: true, signal: activation.signal };
    addEventListener("pointerup", unlock, options);
    addEventListener("keydown", unlock, options);
    addEventListener("click", unlock, options);
  }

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
    if (
      !event.isTrusted ||
      closed ||
      deviceClosed ||
      typeof AudioContext !== "function"
    ) {
      return;
    }
    try {
      context ??= new AudioContext({ sampleRate: rate });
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

  const buses = new Map();
  const listener = {
    x: 0,
    y: 0,
    z: 0,
    vx: 0,
    vy: 0,
    vz: 0,
    fx: 0,
    fy: 0,
    fz: -1,
    ux: 0,
    uy: 1,
    uz: 0,
    model: "inverseclamped",
    doppler: 1
  };
  let capture;
  const deviceNames = [];
  // Discover the default input while the browser loads the WebAssembly host.
  // The first synchronous device query still sees the completed result.
  const inputDevice = navigator.mediaDevices
    ?.enumerateDevices?.()
    .then((devices) => devices.find((device) => device.kind === "audioinput"))
    .catch(() => undefined);
  const db = (gain) => 20 * Math.log10(Math.max(0.0001, gain));
  const clamp = (v, min, max) => Math.max(min, Math.min(v, max));
  function disconnect(nodes) {
    for (const node of nodes) {
      if (node instanceof OscillatorNode) {
        node.stop();
      }
      node.disconnect();
    }
    nodes.length = 0;
  }
  function filter(type, frequency, gain = 1, width = 1) {
    const node = context.createBiquadFilter();
    node.type = type;
    node.frequency.value = clamp(frequency, 1, context.sampleRate / 2);
    node.gain.value = db(gain);
    node.Q.value = width;
    return node;
  }
  function buildBus(bus) {
    const p = bus.params;
    const input = context.createGain(),
      output = context.createGain();
    const nodes = (bus.nodes = [input, output]);
    bus.input = input;
    output.gain.value = p.volume ?? 1;
    output.connect(outputNode());
    let last = input;
    function add(node) {
      last.connect(node);
      last = node;
      nodes.push(node);
      return node;
    }
    function oscillator(param, depth, hz) {
      const osc = context.createOscillator(),
        gain = context.createGain();
      osc.type = p.waveform ?? "sine";
      osc.frequency.value = hz;
      gain.gain.value = depth;
      osc.connect(gain);
      gain.connect(param);
      osc.start();
      nodes.push(osc, gain);
    }
    switch (bus.type) {
      case "echo":
      case "chorus":
      case "flanger": {
        const echo = bus.type === "echo",
          delay = add(context.createDelay(2));
        const base = p.delay ?? (echo ? 0.1 : bus.type === "chorus" ? 0.016 : 0.002);
        delay.delayTime.value = base;
        if (!echo) {
          oscillator(delay.delayTime, base * (p.depth ?? 0.5), p.rate ?? 1);
        }
        const feedback = context.createGain();
        feedback.gain.value = clamp(p.feedback ?? 0.3, -0.99, 0.99);
        const damping = filter("lowpass", 20000 * (1 - (p.damping ?? 0.3)));
        delay.connect(damping);
        damping.connect(feedback);
        feedback.connect(delay);
        nodes.push(feedback, damping);
        break;
      }
      case "ringmodulator": {
        const modulator = add(context.createGain());
        modulator.gain.value = 0;
        oscillator(modulator.gain, 1, p.frequency ?? 440);
        add(filter("highpass", p.highcut ?? 800));
        break;
      }
      case "compressor":
        if (p.enable !== false) {
          add(context.createDynamicsCompressor());
        }
        break;
      case "equalizer":
        add(filter("lowshelf", p.lowcut ?? 200, p.lowgain));
        add(
          filter("peaking", p.lowmidfrequency ?? 500, p.lowmidgain, p.lowmidbandwidth)
        );
        add(
          filter(
            "peaking",
            p.highmidfrequency ?? 3000,
            p.highmidgain,
            p.highmidbandwidth
          )
        );
        add(filter("highshelf", p.highcut ?? 6000, p.highgain));
        break;
      case "distortion": {
        const curve = new Float32Array(2049),
          drive = 1 + 80 * (p.edge ?? 0.2);
        for (let i = 0; i < curve.length; i++) {
          curve[i] = Math.tanh(drive * (i / 1024 - 1)) * (p.gain ?? 0.5);
        }
        const node = add(context.createWaveShaper());
        node.curve = curve;
        node.oversample = "2x";
        add(filter("lowpass", p.lowcut ?? 8000));
        break;
      }
      case "reverb": {
        const length = Math.ceil(
          context.sampleRate * clamp(p.decaytime ?? 1.49, 0.1, 20)
        );
        const impulse = context.createBuffer(2, length, context.sampleRate);
        for (let i = 0; i < 2; i++) {
          const data = impulse.getChannelData(i);
          let seed = 147 + i;
          for (let k = 0; k < length; k++) {
            seed = (Math.imul(seed, 1664525) + 1013904223) | 0;
            data[k] = (seed / 2147483648) * Math.exp((-6.91 * k) / length);
          }
        }
        add(context.createConvolver()).buffer = impulse;
        add(filter("highshelf", 5000, p.highgain ?? 0.89));
        output.gain.value *= p.gain ?? 0.32;
        break;
      }
    }
    last.connect(output);
  }
  function route(graph) {
    const p = graph.settings;
    graph.gain.disconnect();
    disconnect(graph.route);
    graph.channelGains = undefined;
    let node = graph.gain;
    const add = (next) => {
      node.connect(next);
      graph.route.push(next);
      node = next;
      return next;
    };
    let pitch = p.rate ?? 1;
    if (p.mono !== 0 && p.x !== undefined) {
      const pos = [p.x, p.y ?? 0, p.z ?? 0];
      const displacement = pos.map((v, i) => v - (p.relative ? 0 : listener["xyz"[i]]));
      const distance = Math.hypot(...displacement);
      const pan = add(context.createPanner());
      pan.panningModel = "equalpower";
      pan.setPosition(...pos.map((v, i) => v + (p.relative ? listener["xyz"[i]] : 0)));
      pan.setOrientation(p.dx ?? 0, p.dy ?? 0, p.dz ?? 0);
      pan.coneInnerAngle = p.coneInner ?? 360;
      pan.coneOuterAngle = p.coneOuter ?? 360;
      pan.coneOuterGain = clamp(p.coneOuterGain ?? 0, 0, 1);
      pan.rolloffFactor = 0;
      const ref = Math.max(0.00001, p.refDist ?? 1),
        max = Math.max(ref + 0.00001, p.maxDist ?? 1e9);
      const d = listener.model.endsWith("clamped")
        ? clamp(distance, ref, max)
        : distance;
      const rolloff = p.rolloff ?? 1;
      let attenuation = 1;
      if (listener.model.startsWith("linear")) {
        attenuation = 1 - (rolloff * (d - ref)) / (max - ref);
      }
      if (listener.model.startsWith("inverse")) {
        attenuation = ref / Math.max(0.00001, ref + rolloff * (d - ref));
      }
      if (listener.model.startsWith("exponent")) {
        attenuation = Math.pow(Math.max(0.00001, d) / ref, -rolloff);
      }
      add(context.createGain()).gain.value = clamp(
        attenuation,
        p.minVolume ?? 0,
        p.maxVolume ?? 1
      );
      if (p.air > 0) {
        add(filter("highshelf", 5000, Math.exp(-0.005 * p.air * distance)));
      }
      if (distance > 0 && listener.doppler > 0) {
        const radial = (object) =>
          displacement.reduce(
            (v, x, i) => v + ((object["v" + "xyz"[i]] ?? 0) * x) / distance,
            0
          );
        const speed = 343.3 / listener.doppler;
        pitch *= clamp(
          (speed + radial(listener)) / Math.max(0.01, speed + radial(p)),
          0.125,
          8
        );
      }
    }
    graph.rate = clamp(pitch, 0.001, 1024);
    for (const source of graph.sources) {
      if (source.playbackRate) {
        source.playbackRate.value = graph.rate;
      }
    }
    if (graph.media) {
      graph.media.element.playbackRate = graph.rate;
    }
    const applyFilter = (kind, high, low) => {
      if (!kind || kind === "none") {
        return;
      }
      if (kind !== "highpass") {
        add(filter("highshelf", 5000, high ?? 1));
      }
      if (kind !== "lowpass") {
        add(filter("lowshelf", 250, low ?? 1));
      }
    };
    if (p.leftGain !== undefined || p.rightGain !== undefined) {
      const split = context.createChannelSplitter(2);
      const merge = context.createChannelMerger(2);
      const left = context.createGain(),
        right = context.createGain();
      left.gain.value = clamp(p.leftGain ?? 1, 0, 4);
      right.gain.value = clamp(p.rightGain ?? 1, 0, 4);
      graph.channelGains = { left, right };
      node.connect(split);
      split.connect(left, 0);
      split.connect(right, 1);
      left.connect(merge, 0, 0);
      right.connect(merge, 0, 1);
      graph.route.push(split, left, right, merge);
      node = merge;
    }
    const send = buses.get(p.send);
    if (send) {
      if (!send.input) {
        buildBus(send);
      }
      const direct = node;
      applyFilter(p.sendFilter, p.sendHigh, p.sendLow);
      add(context.createGain()).gain.value = p.sendVolume ?? 1;
      node.connect(send.input);
      node = direct;
    }
    if (p.filter && p.filter !== "none") {
      applyFilter(p.filter, p.filterHigh, p.filterLow);
      add(context.createGain()).gain.value = p.filterVolume ?? 1;
    }
    node.connect(outputNode());
    return graph.rate;
  }
  function stopCapture() {
    const current = capture;
    capture = undefined;
    if (current) {
      current.cancelled = true;
      current.processor?.disconnect();
      current.source?.disconnect();
      for (const track of current.stream?.getTracks() ?? []) {
        track.stop();
      }
    }
  }
  async function startCapture(state) {
    try {
      const stream = await navigator.mediaDevices.getUserMedia({
        audio: {
          channelCount: state.channels,
          sampleRate: state.rate,
          autoGainControl: false,
          echoCancellation: false,
          noiseSuppression: false
        }
      });
      if (capture !== state || state.cancelled || closed) {
        for (const track of stream.getTracks()) {
          track.stop();
        }
        return;
      }
      state.stream = stream;
      state.source = context.createMediaStreamSource(stream);
      const processor = (state.processor = context.createScriptProcessor(
        1024,
        state.channels,
        1
      ));
      let next = 0;
      processor.onaudioprocess = (event) => {
        if (state.cancelled) {
          return;
        }
        const input = event.inputBuffer;
        const channels = Array.from({ length: state.channels }, (_, i) =>
          input.getChannelData(i)
        );
        const stride = input.sampleRate / state.rate;
        for (; next < input.length; next += stride) {
          if (state.frames >= state.limit) {
            break;
          }
          for (let ch = 0; ch < state.channels; ch++) {
            const value = clamp(channels[ch][Math.floor(next)], -1, 1);
            state.data[state.frames * state.channels + ch] =
              state.bits === 8
                ? clamp(Math.round(128 + value * 128), 0, 255)
                : clamp(Math.round(value * 32768), -32768, 32767);
          }
          state.frames++;
        }
        next = Math.max(0, next - input.length);
        if (state.frames >= state.limit) {
          stopCapture();
          state.recording = false;
          capture = state;
        }
      };
      state.source.connect(processor);
      processor.connect(context.destination);
      state.recording = true;
    } catch {
      if (capture === state) {
        stopCapture();
      }
    } finally {
      state.pending = false;
    }
  }
  function mixer(q) {
    switch (q.op) {
      case "deviceOpen":
        try {
          deviceClosed = false;
          if (activation.signal.aborted) {
            armActivation();
          }
          context ??= new AudioContext({ sampleRate: rate });
          void context.resume().catch(() => {});
          return { ready: !mixFailed && context.state === "running" };
        } catch {
          return { error: "unavailable" };
        }
      case "deviceReady":
        return { ready: !mixFailed && context?.state === "running" };
      case "deviceClose": {
        deviceClosed = true;
        stopCapture();
        for (const id of graphs.keys()) {
          release(id);
        }
        for (const bus of buses.values()) {
          disconnect(bus.nodes);
          bus.input = undefined;
        }
        stopProcessing();
        mixFailed = false;
        mixInput?.disconnect();
        mixInput = undefined;
        master?.disconnect();
        master = undefined;
        const previous = context;
        context = undefined;
        if (previous) {
          void previous.close().catch(() => {});
        }
        armActivation();
        return {};
      }
      case "masterVolume":
        masterVolume = clamp(Number.isFinite(q.volume) ? q.volume : 1, 0, 4);
        if (master) {
          master.gain.value = masterVolume;
        }
        return {};
      case "masterState":
        return { volume: masterVolume };
      case "voiceInfo": {
        const graph = graphs.get(q.id);
        return graph
          ? {
              volume: graph.gain.gain.value,
              rate: graph.rate,
              leftGain: graph.channelGains?.left.gain.value ?? 1,
              rightGain: graph.channelGains?.right.gain.value ?? 1
            }
          : { error: "voice" };
      }
      case "devices":
        return { devices: deviceNames };
      case "recordPermission":
        return { granted: true };
      case "recordStart": {
        if (!context || !navigator.mediaDevices?.getUserMedia || !deviceNames.length) {
          return { error: "unavailable" };
        }
        if (
          ![8, 16].includes(q.bits) ||
          ![1, 2].includes(q.channels) ||
          !Number.isInteger(q.samples) ||
          q.samples <= 0 ||
          q.samples > 16777216 ||
          !(q.rate >= 8000 && q.rate <= 192000)
        ) {
          return { error: "format" };
        }
        stopCapture();
        const data =
          q.bits === 8
            ? new Uint8Array(q.samples * q.channels)
            : new Int16Array(q.samples * q.channels);
        capture = {
          pending: true,
          recording: false,
          frames: 0,
          limit: q.samples,
          bits: q.bits,
          rate: q.rate,
          channels: q.channels,
          data
        };
        void startCapture(capture);
        return { pending: true };
      }
      case "recordPause": {
        const state = capture;
        stopCapture();
        if (state) {
          state.recording = false;
          state.pending = false;
          capture = state;
        }
        return {};
      }
      case "recordStop":
        stopCapture();
        return {};
      case "recordState":
        return {
          recording: capture?.recording ?? false,
          pending: capture?.pending ?? false,
          samples: capture?.frames ?? 0,
          bits: capture?.bits ?? 16,
          rate: capture?.rate ?? 44100,
          channels: capture?.channels ?? 1
        };
      case "recordConsume": {
        if (
          !capture ||
          !Number.isInteger(q.count) ||
          q.count < 0 ||
          q.count > capture.frames
        ) {
          return { error: "request" };
        }
        capture.data.copyWithin(
          0,
          q.count * capture.channels,
          capture.frames * capture.channels
        );
        capture.frames -= q.count;
        return {};
      }
      case "recordData": {
        if (
          !capture ||
          !Number.isInteger(q.first) ||
          !Number.isInteger(q.count) ||
          q.first < 0 ||
          q.count < 0 ||
          q.count > 4096
        ) {
          return { error: "request" };
        }
        const frames = clamp(capture.frames - q.first, 0, q.count);
        return {
          frames,
          data: Array.from(
            capture.data.subarray(
              q.first * capture.channels,
              (q.first + frames) * capture.channels
            )
          )
        };
      }
      case "listenerState":
        return listener;
      case "distanceModel":
        if (!/^(none|(linear|inverse|exponent)(clamped)?)$/.test(q.model)) {
          return { error: "model" };
        }
        listener.model = q.model;
        break;
      case "listener":
        for (const key of Object.keys(listener)) {
          if (Number.isFinite(q[key])) {
            listener[key] = q[key];
          }
        }
        if (context) {
          context.listener.setPosition(listener.x, listener.y, listener.z);
          context.listener.setOrientation(
            listener.fx,
            listener.fy,
            listener.fz,
            listener.ux,
            listener.uy,
            listener.uz
          );
        }
        break;
      case "effectSupport":
        return { supported: typeof AudioContext === "function", scene: 64, source: 1 };
      case "effectList":
        return { effects: [...buses.keys()] };
      case "effectInfo": {
        const bus = buses.get(q.name);
        return bus
          ? { type: bus.type, volume: bus.params.volume ?? 1, ...bus.params }
          : { error: "none" };
      }
      case "effectDefine": {
        const previous = buses.get(q.name);
        if (!q.name || typeof q.name !== "string") {
          return { error: "name" };
        }
        if (!previous && buses.size >= 64) {
          return { error: "full" };
        }
        if (
          ![
            "chorus",
            "compressor",
            "distortion",
            "echo",
            "equalizer",
            "flanger",
            "reverb",
            "ringmodulator"
          ].includes(q.type)
        ) {
          return { error: "type" };
        }
        const params = { ...(q.merge ? previous?.params : {}), ...q.settings };
        if (previous) {
          disconnect(previous.nodes);
        }
        buses.set(q.name, { type: q.type, params, nodes: [] });
        break;
      }
      case "effectRemove": {
        const previous = buses.get(q.name);
        if (!previous) {
          return { removed: false };
        }
        disconnect(previous.nodes);
        buses.delete(q.name);
        break;
      }
      default:
        return { error: "request" };
    }
    for (const graph of graphs.values()) {
      route(graph);
    }
    return q.op === "effectDefine"
      ? { ok: true }
      : q.op === "effectRemove"
        ? { removed: true }
        : {};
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
      disconnect(graph.route);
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
    node.playbackRate.value = graph.rate;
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
        case "mixer":
          return JSON.stringify(mixer(JSON.parse(id)));
        case "configure": {
          if (!graph) {
            return 0;
          }
          Object.assign(graph.settings, JSON.parse(args[0]));
          return route(graph);
        }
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
        case "pcmBegin":
          buffers.set(
            id,
            new AudioBuffer({ length: args[0], numberOfChannels: 2, sampleRate: rate })
          );
          return true;
        case "pcmWrite": {
          const data = JSON.parse(args[0]);
          const buffer = buffers.get(id);
          if (!buffer) {
            return false;
          }
          const left = buffer.getChannelData(0),
            right = buffer.getChannelData(1);
          for (let n = 0; n < data.samples.length / 2; n++) {
            left[data.offset + n] = data.samples[n * 2];
            right[data.offset + n] = data.samples[n * 2 + 1];
          }
          return true;
        }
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
          gain.connect(outputNode());
          graphs.set(id, {
            gain,
            sources: new Set(),
            route: [],
            rate: 1,
            settings: {}
          });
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
      const input = await inputDevice;
      if (closed) {
        return;
      }
      if (input) {
        deviceNames.push(input.label || "Default recording device");
      }
      armActivation();
    },
    call(request) {
      return command?.(effect, resources.length, request);
    },
    callValue(request) {
      if (Array.isArray(request)) {
        if (request.length === 2 && request[0] === "mixStart") {
          return startProcessing(request[1]);
        }
        if (request.length === 1 && request[0] === "mixStop") {
          stopProcessing();
          return !mixFailed;
        }
      }
      return stage?.(effect, request) ?? false;
    },
    dispose() {
      if (closed) {
        return;
      }
      closed = true;
      stopProcessing();
      stopCapture();
      for (const bus of buses.values()) {
        disconnect(bus.nodes);
      }
      buses.clear();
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
