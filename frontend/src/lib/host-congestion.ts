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
  /// Frames this viewer is losing per minute, measured by the host over its
  /// own ten-second window. Cores older than 0.12.196 do not send it, so the
  /// panel shows no trend rather than inventing one from local polls.
  drop_rate_per_min?: number
}

export type PressureLevel = 'ok' | 'queue' | 'control' | 'drops'

/// A quarter second of 16 Mbit/s video. Below this a backlog is the normal
/// in-flight window, not something an operator needs to act on.
export const BACKLOG_WARN_BYTES = 512 * 1024

/// Classify one session. A lifetime drop count alone does not mean the viewer
/// is losing frames *now*: it stays non-zero after a single stutter, so with
/// only that number a session reads as congested forever. When the host sends
/// its own windowed rate (0.12.196 and later) the rate decides; older cores
/// have nothing better than the lifetime count, which keeps their behaviour
/// unchanged. Drops outrank a control backlog because lost frames are
/// irreversible, and a control backlog outranks a video backlog because it
/// delays the viewer's own input replies.
export function sessionPressure(pressure: SessionPressure): PressureLevel {
  const dropping =
    pressure.drop_rate_per_min !== undefined
      ? pressure.drop_rate_per_min > 0
      : (pressure.egress_drops ?? 0) > 0
  if (dropping) return 'drops'
  if ((pressure.control_backlog_bytes ?? 0) > 0) return 'control'
  if ((pressure.backlog_bytes ?? 0) >= BACKLOG_WARN_BYTES) return 'queue'
  return 'ok'
}
