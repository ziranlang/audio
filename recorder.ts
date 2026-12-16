import { parseJson, service } from "ziran";

const transport = service("audio");

function request(
  op: string,
  fields: Record<string, number> = {}
): Record<string, unknown> {
  const result = parseJson(transport(JSON.stringify({ op, ...fields })) ?? "").value;
  return result && typeof result === "object"
    ? (result as Record<string, unknown>)
    : { error: "unavailable" };
}

export interface RecordingState {
  pending: boolean;
  recording: boolean;
  samples: number;
  failed: boolean;
}

/** Inspect the current input stream without requesting permission or starting it. */
export function recordingState(): RecordingState {
  const value = request("recordState");
  return {
    pending: value.pending === true,
    recording: value.recording === true,
    samples: typeof value.samples === "number" ? value.samples : 0,
    failed: !!value.error
  };
}

export interface Recording {
  /** Permission requests are asynchronous in the browser. */
  state: () => RecordingState;
  /** Freeze capture, retaining samples until cancel. */
  finish: () => void;
  /** Read at most 4096 mono signed 16-bit samples. */
  read: (first: number, count: number) => number[];
  /** Close the input device and discard all captured bytes. */
  cancel: () => void;
}

/** One microphone per audio service. Mono 16kHz PCM, bounded to 60 seconds.
 * Hosts must declare microphone permission on Android; the service requests it. */
export function record(): Recording {
  let ended = false;
  let started = false;
  let failed = false;
  function start() {
    const permission = request("recordPermission");
    if (permission.pending) {
      return;
    }
    if (!permission.granted) {
      failed = true;
      return;
    }
    const initial = request("recordStart", {
      rate: 16000,
      bits: 16,
      channels: 1,
      samples: 960000
    });
    failed = !!initial.error;
    started = !failed;
  }
  start();
  return {
    state: () => {
      if (!ended && !failed && !started) {
        start();
      }
      if (ended || failed) {
        return { pending: !started, recording: false, samples: 0, failed };
      }
      const state = recordingState();
      state.pending = !started || state.pending;
      return state;
    },
    finish: () => {
      if (!ended && !failed) {
        request("recordPause");
      }
    },
    read: (first, count) => {
      if (ended || failed) {
        return [];
      }
      const value = request("recordData", {
        first,
        count: Math.min(4096, Math.max(0, count))
      });
      return Array.isArray(value.data) ? (value.data as number[]) : [];
    },
    cancel: () => {
      if (!ended) {
        request("recordStop");
      }
      ended = true;
    }
  };
}
