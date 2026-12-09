/// Per-session send pressure, the way `/api/stats` reports it. The host keeps
/// three independent numbers: video frames it had to sacrifice (the bounded
/// writer refused them), video bytes still waiting behind that writer, and
/// reliable-channel bytes (input/clipboard replies) waiting behind a full write
/// window. Read together they tell a slow viewer apart from a host that is
/// merely busy: a backlog with zero drops is a viewer that is behind, drops
/// mean frames were thrown away, and a control backlog means its replies are
/// late.
export interface SessionPressure {
  /// Video frames the transport refused to queue. Cores older than 0.12.190 do
  /// not send it, so it stays optional and missing means zero.
  egress_drops?: number
  /// Video bytes still held by the bounded writer.
  backlog_bytes?: number
  /// Reliable-channel bytes held behind a full write window.
  control_backlog_bytes?: number
}

export type PressureLevel = 'ok' | 'queue' | 'control' | 'drops'

/// A quarter second of 16 Mbit/s video. Below this a backlog is the normal
/// in-flight window, not something an operator needs to act on.
export const BACKLOG_WARN_BYTES = 512 * 1024

/// Classify one session. Drops outrank a control backlog because lost frames
/// are irreversible, and a control backlog outranks a video backlog because it
/// delays the viewer's own input replies.
export function sessionPressure(pressure: SessionPressure): PressureLevel {
  if ((pressure.egress_drops ?? 0) > 0) return 'drops'
  if ((pressure.control_backlog_bytes ?? 0) > 0) return 'control'
  if ((pressure.backlog_bytes ?? 0) >= BACKLOG_WARN_BYTES) return 'queue'
  return 'ok'
}

/// One poll of a session's lifetime drop counter. The counter only grows, so a
/// pair of samples says how fast frames are being lost right now — which a
/// single reading cannot: a viewer that dropped 40 frames while reconnecting
/// and a viewer losing 40 frames a second look identical in the total.
export interface PressureSample {
  drops: number
  at: number
}

/// Long enough that one stutter does not read as a crisis, short enough that a
/// viewer still losing frames is flagged while it is still losing them.
export const DROP_WINDOW_MS = 10_000

/// Keep the samples inside the window, then append the new one. The newest
/// sample always survives so a slow poll still leaves a reading behind.
export function appendPressureSample(
  samples: PressureSample[],
  sample: PressureSample,
  windowMs: number = DROP_WINDOW_MS,
): PressureSample[] {
  const cutoff = sample.at - windowMs
  return [...samples.filter((entry) => entry.at >= cutoff), sample]
}

/// Frames lost per minute across the window. Null when there is nothing to
/// divide by: a single sample, a window shorter than a second, or a counter
/// that went backwards because the host restarted the session.
export function dropRatePerMinute(samples: PressureSample[]): number | null {
  if (samples.length < 2) return null
  const first = samples[0]
  const last = samples[samples.length - 1]
  const span = last.at - first.at
  if (span < 1000) return null
  const lost = last.drops - first.drops
  if (lost < 0) return null
  return Math.round((lost / span) * 60_000)
}
