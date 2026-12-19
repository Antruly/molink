/// The host's `cursor-position` reports as the page received them.
///
/// The pointer-lock probe checks that the host's cursor report lands where
/// its own pointer read says it should. It used to read the reports off the
/// page's WebSocket frames, which stops working once the page moves its
/// session onto WebTransport. Recording them here keeps the criterion on the
/// host's message whichever transport carried it.
export interface CursorPositionSample {
  /** When the page handled the message, `Date.now()` milliseconds. */
  atMs: number
  x: number
  y: number
  visible: boolean
}

const kMaxSamples = 256
const samples: CursorPositionSample[] = []

export function noteCursorPosition(
  position: { x: number; y: number; visible: boolean },
  atMs: number = Date.now(),
): void {
  samples.push({
    atMs,
    x: position.x,
    y: position.y,
    visible: position.visible,
  })
  if (samples.length > kMaxSamples) samples.shift()
}

export function readCursorPositions(): CursorPositionSample[] {
  return samples.slice()
}

export function resetCursorPositions(): void {
  samples.length = 0
}

/// Installs the reader a probe evaluates with CDP:
///
///   window.__molinkCursorPositions.read()   -> [{atMs, x, y, visible}]
///   window.__molinkCursorPositions.reset()
///
/// Plain function on `window`, like the frame-age reader: nothing in the app
/// calls it, and a page nobody probes pays only the small buffer.
export function installCursorPositionProbe(): void {
  const target = window as unknown as {
    __molinkCursorPositions?: {
      read: () => CursorPositionSample[]
      reset: () => void
    }
  }
  target.__molinkCursorPositions = {
    read: readCursorPositions,
    reset: resetCursorPositions,
  }
}
