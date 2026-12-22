/// The `capture` block `/api/device` (and `/api/state`) carries: whether the
/// host runs its platform's real grabber, which backend that is, and the note
/// saying why it fell back (`--no-capture`, a missing screen-recording grant,
/// a display server that never came up).
export interface HostCaptureCounts {
  available?: boolean
  backend?: string
  note?: string
}

/// `/api/stats.capture` also reports whether the capture loop is running; a
/// stopped loop keeps its backend name but the cards mark it as stopped.
export interface HostCaptureStatus extends HostCaptureCounts {
  running?: boolean
}

/// The change-detection fields `/api/stats.capture` adds on top of the
/// backend name: how the source notices change and how many screen reads the
/// last window took. Kept separate so the chip helper above stays the small
/// `/api/device` shape it was written for.
export interface HostCapturePathCounts extends HostCaptureCounts {
  damage?: string
  full_grabs?: number
  rect_grabs?: number
  tile_scan?: number
  tile_total?: number
  damage_rects?: number
  damage_area?: number
}

/// Lifetime frame counters `/api/stats.capture` carries: how many frames the
/// capture published since start and how many of them were keyframes. Absent
/// on cores that do not report them.
export interface HostCaptureFrameCounts {
  frames?: number
  keyframes?: number
}

/// One row's worth of the capture-path story: which label names the change
/// source, which hint explains the counts, and the optional spread sentence
/// when the last change arrived as several rectangles.
export interface CapturePathView {
  valueKey: string
  hintKey: string
  hintParams: Record<string, number>
  spread?: { rects: number; area: number }
}

function text(value: unknown): string {
  return typeof value === 'string' ? value.trim() : ''
}

/// What the home page's screen-capture chip should say on hover: the backend
/// that grabs frames, or why the host is on its synthetic source. Null when
/// the core does not report the block, or reports nothing worth printing (a
/// working host without a backend name, a fallback host without a note) — the
/// chip then stays a plain label instead of an empty tooltip.
export function captureChipHint(
  capture: HostCaptureCounts | null | undefined,
): { kind: 'backend' | 'note'; value: string } | null {
  if (!capture) return null
  const available = capture.available === true
  const backend = text(capture.backend)
  const note = text(capture.note)
  if (available) {
    // "none" is the core's placeholder for a missing backend, never a name.
    return backend === '' || backend === 'none'
      ? null
      : { kind: 'backend', value: backend }
  }
  return note === '' ? null : { kind: 'note', value: note }
}

/// How the stats cards print the capture backend row: the backend name, a
/// stopped flag when `/api/stats.capture.running` is false, and the hover hint
/// from `captureChipHint`. Null when the host reports no backend name (an old
/// core without the block), so the cards keep their dash and add no tooltip.
export function captureBackendView(
  capture: HostCaptureStatus | null | undefined,
): {
  name: string
  stopped: boolean
  hint: { kind: 'backend' | 'note'; value: string } | null
} | null {
  const name = text(capture?.backend)
  if (name === '') return null
  return {
    name,
    stopped: capture?.running === false,
    hint: captureChipHint(capture),
  }
}

/// How often the capture has published a keyframe since start, as
/// `keyframes/frames`. Null when the host published nothing yet or does not
/// report the counters, so both cards hide the row instead of printing 0/0.
export function captureKeyframesView(
  capture: HostCaptureFrameCounts | null | undefined,
): { keyframes: number; frames: number } | null {
  const frames = capture?.frames ?? 0
  const keyframes = capture?.keyframes
  if (frames <= 0 || keyframes === undefined) return null
  return { keyframes, frames }
}

/// How the host notices screen changes, in the same words the full stats card
/// uses. Null means the backend did not report a split (synthetic frames, or
/// an older core), so both cards hide the row instead of printing a dash.
export function capturePathView(
  capture: HostCapturePathCounts | null | undefined,
): CapturePathView | null {
  if (!capture) return null
  const full = capture.full_grabs ?? 0
  const scan = capture.tile_scan ?? 0
  const total = capture.tile_total ?? 0
  if (capture.damage === 'xcb' || capture.damage === 'timer-only') {
    const view: CapturePathView = {
      valueKey:
        capture.damage === 'xcb' ? 'stats.damageWatch' : 'stats.timerPoll',
      hintKey: 'stats.capturePathHint',
      hintParams: { full, rect: capture.rect_grabs ?? 0, scan, total },
    }
    const rects = capture.damage_rects ?? 0
    if (rects > 1) {
      view.spread = { rects, area: capture.damage_area ?? 0 }
    }
    return view
  }
  if (capture.damage === 'dxgi') {
    return {
      valueKey: 'stats.dxgiRects',
      hintKey: 'stats.capturePathHintDxgi',
      hintParams: { full, scan, total },
    }
  }
  return null
}
