import type { Resource } from "ziran";
import { native, service } from "ziran";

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

type Transport = (request: string) => string | undefined;
const host = service("audio");
const playSound: (
  transport: Transport,
  sound: Resource,
  options: PlayOptions
) => number = native("audio.play");
const playParts: (transport: Transport, parts: Part[], options: PlayOptions) => number =
  native("audio.playSequence");
const stopVoice: (transport: Transport, voice: number) => void = native("audio.stop");
const pauseVoice: (transport: Transport, voice: number) => void = native("audio.pause");
const resumeVoice: (transport: Transport, voice: number) => void =
  native("audio.resume");
const stopVoices: (transport: Transport) => void = native("audio.stopAll");
const voicePlaying: (transport: Transport, voice: number) => boolean =
  native("audio.isPlaying");
const setVoiceVolume: (transport: Transport, voice: number, volume: number) => void =
  native("audio.setVolume");
const soundDuration: (transport: Transport, sound: Resource) => number =
  native("audio.duration");

/** Starts a sound and returns its voice, or 0 when it cannot play. */
export function play(sound: Resource, options: PlayOptions = {}): number {
  return playSound(host, sound, options);
}

/** Plays PARTS one after another as a single voice, such as narration. */
export function playSequence(parts: Part[], options: PlayOptions = {}): number {
  return playParts(host, parts, options);
}

export function stop(voice: number) {
  stopVoice(host, voice);
}

/** Holds a voice where it is; resume continues it. */
export function pause(voice: number) {
  pauseVoice(host, voice);
}

export function resume(voice: number) {
  resumeVoice(host, voice);
}

export function stopAll() {
  stopVoices(host);
}

export function isPlaying(voice: number): boolean {
  return voicePlaying(host, voice);
}

export function setVolume(voice: number, volume: number) {
  setVoiceVolume(host, voice, volume);
}

/** The sound's length in seconds, or 0 when it cannot be decoded. */
export function duration(sound: Resource): number {
  return soundDuration(host, sound);
}
