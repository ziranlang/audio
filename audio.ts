import { parseJson } from "ziran";
import type { Resource } from "ziran";
import { service } from "ziran/host";

/*
 * Sound playback for imported Opus and WAV files. Each play starts its own
 * voice; voices mix together and can be stopped, looped or turned down.
 *
 *   import chime from "./chime.opus";
 *   const voice = play(chime, { volume: 0.8 });
 *   stop(voice);
 */

export interface PlayOptions {
  /** 0 is silent, 1 is the sound as recorded (up to 4). */
  volume?: number;
  /** Repeat until stopped. */
  loop?: boolean;
}

const host = service("audio");

function call(request: unknown): Record<string, unknown> | undefined {
  const reply = host(JSON.stringify(request));
  if (reply === undefined) {
    return undefined;
  }
  const parsed = parseJson(reply);
  if (!parsed.ok || typeof parsed.value !== "object" || parsed.value === null) {
    return undefined;
  }
  const value = parsed.value as Record<string, unknown>;
  return value.error === undefined ? value : undefined;
}

/** Starts a sound and returns its voice, or 0 when it cannot play. */
export function play(sound: Resource, options: PlayOptions = {}): number {
  const result = call({
    op: "play",
    sound: sound.__ziranResource,
    volume: options.volume === undefined ? 1 : options.volume,
    loop: options.loop === true
  });
  return result !== undefined && typeof result.id === "number" ? result.id : 0;
}

/** One part of a sequence: a range of a sound, or a pause. Times in seconds. */
export interface Part {
  sound?: Resource;
  /** Where to start in the sound. */
  start?: number;
  /** How much of the sound to play; to its end when omitted. */
  duration?: number;
  /** A pause instead of a sound. */
  silence?: number;
}

/** Plays PARTS one after another as a single voice, such as narration. */
export function playSequence(parts: Part[], options: PlayOptions = {}): number {
  const request: Record<string, unknown>[] = parts.map((part) =>
    part.sound === undefined
      ? { silence: part.silence === undefined ? 0 : part.silence }
      : {
          sound: part.sound.__ziranResource,
          start: part.start === undefined ? 0 : part.start,
          duration: part.duration === undefined ? -1 : part.duration
        }
  );
  const result = call({
    op: "sequence",
    parts: request,
    volume: options.volume === undefined ? 1 : options.volume,
    loop: options.loop === true
  });
  return result !== undefined && typeof result.id === "number" ? result.id : 0;
}

export function stop(voice: number) {
  call({ op: "stop", id: voice });
}

/** Holds a voice where it is; resume continues it. */
export function pause(voice: number) {
  call({ op: "pause", id: voice });
}

export function resume(voice: number) {
  call({ op: "resume", id: voice });
}

export function stopAll() {
  call({ op: "stopAll" });
}

export function isPlaying(voice: number): boolean {
  const result = call({ op: "playing", id: voice });
  return result !== undefined && result.playing === true;
}

export function setVolume(voice: number, volume: number) {
  call({ op: "volume", id: voice, volume: volume });
}

/** The sound's length in seconds, or 0 when it cannot be decoded. */
export function duration(sound: Resource): number {
  const result = call({ op: "duration", sound: sound.__ziranResource });
  return result !== undefined && typeof result.seconds === "number"
    ? result.seconds
    : 0;
}
