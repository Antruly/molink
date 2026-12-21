import type { AudioQuality } from './audio-quality.ts'

/// Loopback audio state as the stats card reads it off `/api/stats`.
//
// `available: false` means the host has no audio backend; the core also sends
// `note` with the reason (no sound server, no default output, or the device's
// sample format). A core that predates the note leaves it out, so an unavailable
// block still gets a row, just without a reason to show.
export interface HostAudioCounts {
  available?: boolean
  note?: string
  backend?: string
}

export interface AudioVerdict {
  /// The host can record and serve audio.
  available: boolean
  /// The host cannot serve audio, whether or not it explains why.
  off: boolean
  /// Why the host has no audio, empty when an older core did not send one.
  note: string
  /// Backend that actually records loopback (pulse, pipewire, wasapi...),
  /// empty when an older core did not send one.
  backend: string
}

/// A session's `welcome.audio_note`: the host's own reason it has no loopback
/// audio. Only meaningful when `welcome.audio` is not true — a working host
/// never sends it, and from an older core it is simply absent. Blank or
/// non-string values are dropped so the toolbar does not show an empty reason.
export function welcomeAudioNote(
  welcome: { audio?: boolean; audio_note?: string } | null | undefined,
): string {
  if (!welcome || welcome.audio === true) return ''
  const note = welcome.audio_note
  return typeof note === 'string' ? note.trim() : ''
}

/// A session's `welcome.audio_backend`: which backend feeds the loopback
/// (pulse, pipewire, wasapi...). Only meaningful when `welcome.audio` is true —
/// a host with no audio never sends it, and an older core that predates the
/// field leaves it out. Blank or non-string values are dropped so the toolbar
/// does not show an empty backend name.
export function welcomeAudioBackend(
  welcome: { audio?: boolean; audio_backend?: string } | null | undefined,
): string {
  if (!welcome || welcome.audio !== true) return ''
  const backend = welcome.audio_backend
  return typeof backend === 'string' ? backend.trim() : ''
}

/// The host audio quality profile `/api/stats.audio.quality` reports, as the
/// stats card shows it. Empty when an older core omits the field or sends a
/// profile this build does not know — the row is then hidden instead of
/// claiming `balanced`, which is only the settings default.
export function statsAudioQuality(quality: unknown): AudioQuality | '' {
  return quality === 'high' || quality === 'balanced' || quality === 'low'
    ? quality
    : ''
}

/// A session's `welcome.audio_quality`: the host's loopback profile
/// (high/balanced/low), as the viewer toolbar names it. Empty when `audio` is
/// not true, or when an older host omits the field or sends a profile this
/// build does not know — the toolbar then leaves the quality out instead of
/// claiming the default `balanced`.
export function welcomeAudioQuality(
  welcome: { audio?: boolean; audio_quality?: unknown } | null | undefined,
): AudioQuality | '' {
  if (!welcome || welcome.audio !== true) return ''
  return statsAudioQuality(welcome.audio_quality)
}

/// Output format the audio hub hands to viewers, e.g. "24 kHz · 单声道".
/// Shared by both stats cards so the live summary names the same format (and
/// the same downmix) the full card reports.
export function audioFormatText(
  sampleRate: number,
  channels: number,
  mono: string,
  stereo: string,
): string {
  const rate =
    sampleRate >= 1000
      ? `${Math.round(sampleRate / 1000)} kHz`
      : `${sampleRate} Hz`
  const layout = channels === 1 ? mono : channels === 2 ? stereo : `${channels} ch`
  return `${rate} · ${layout}`
}

/// Null when the core does not report the block at all.
export function audioVerdict(
  audio: HostAudioCounts | null | undefined,
): AudioVerdict | null {
  if (!audio) return null
  const available = audio.available === true
  const note = typeof audio.note === 'string' ? audio.note.trim() : ''
  const backend = typeof audio.backend === 'string' ? audio.backend.trim() : ''
  return { available, off: !available, note, backend }
}

/// What the home page's audio chip should say on hover, from the same `audio`
/// block `/api/state` and `/api/info` carry: the backend that feeds loopback
/// when the host has audio, or the reason it has none. Null when the core does
/// not report the block, or reports nothing worth printing (an available host
/// without a backend name, an off host without a note) — the chip then stays a
/// plain label instead of an empty tooltip.
export function audioChipHint(
  audio: HostAudioCounts | null | undefined,
): { kind: 'backend' | 'note'; value: string } | null {
  const verdict = audioVerdict(audio)
  if (!verdict) return null
  if (verdict.available) {
    return verdict.backend === ''
      ? null
      : { kind: 'backend', value: verdict.backend }
  }
  return verdict.note === '' ? null : { kind: 'note', value: verdict.note }
}
