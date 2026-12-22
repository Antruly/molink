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

/// The one-line verdict beside a session's pressure counts, in the same
/// words both stats cards use. Null when the session is not under pressure,
/// so a healthy viewer prints no warning at all. Keeping the wording here
/// means the full card and the summary card cannot drift apart.
export interface PressureNote {
  level: Exclude<PressureLevel, 'ok'>
  key:
    | 'stats.pressureDropRate'
    | 'stats.pressureDrops'
    | 'stats.pressureControl'
    | 'stats.pressureQueue'
  params: { value: number }
}

export function sessionPressureNote(
  pressure: SessionPressure,
): PressureNote | null {
  const level = sessionPressure(pressure)
  if (level === 'ok') return null
  if (level === 'drops') {
    const rate = pressure.drop_rate_per_min ?? 0
    if (rate > 0) {
      return {
        level,
        key: 'stats.pressureDropRate',
        params: { value: rate },
      }
    }
    return {
      level,
      key: 'stats.pressureDrops',
      params: { value: pressure.egress_drops ?? 0 },
    }
  }
  if (level === 'control') {
    return {
      level,
      key: 'stats.pressureControl',
      params: { value: pressure.control_backlog_bytes ?? 0 },
    }
  }
  return {
    level,
    key: 'stats.pressureQueue',
    params: { value: Math.round((pressure.backlog_bytes ?? 0) / 1024) },
  }
}

/// The three pressure numbers as the session line prints them: frames
/// sacrificed, video KiB waiting, control bytes waiting. Returns null when all
/// three are zero, so a healthy viewer carries no pressure text at all rather
/// than a row of zeros. Queue KiB is rounded the same way the full stats card
/// prints it, so the two cards never disagree about the same session.
export function sessionPressureCounts(
  pressure: SessionPressure,
): { drops: number; queueKiB: number; control: number } | null {
  const drops =
    Number.isFinite(pressure.egress_drops) && pressure.egress_drops! > 0
      ? pressure.egress_drops!
      : 0
  const backlog =
    Number.isFinite(pressure.backlog_bytes) && pressure.backlog_bytes! > 0
      ? pressure.backlog_bytes!
      : 0
  const control =
    Number.isFinite(pressure.control_backlog_bytes) &&
    pressure.control_backlog_bytes! > 0
      ? pressure.control_backlog_bytes!
      : 0
  if (drops === 0 && backlog === 0 && control === 0) return null
  return { drops, queueKiB: Math.round(backlog / 1024), control }
}

/// A viewer whose last health sample is older than this is shown as stale in
/// both stats cards. A live viewer reports every second, so six seconds means
/// the numbers beside it describe a viewer that stopped answering rather than
/// a slow poll.
export const VIEWER_STALE_MS = 6000

export function sessionStale(ageMs?: number): boolean {
  return Number.isFinite(ageMs) && ageMs! > VIEWER_STALE_MS
}

/// How the session row narrates the host's windowed drop rate next to the
/// lifetime counts: a live rate while frames are still being lost, `settled`
/// once the lifetime count is non-zero but the host's window reads zero, and
/// nothing when no frame was lost or the core does not report a rate.
export type DropTrend = { rate: number } | 'settled'

export function sessionDropTrend(pressure: SessionPressure): DropTrend | null {
  const drops = pressure.egress_drops ?? 0
  const rate = pressure.drop_rate_per_min
  if (drops <= 0 || rate === undefined || !Number.isFinite(rate)) return null
  return rate > 0 ? { rate } : 'settled'
}
