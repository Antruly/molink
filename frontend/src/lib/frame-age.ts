/**
 * Capture-to-page latency.
 *
 * Every frame packet carries the host's capture timestamp (`tsUs`, epoch
 * microseconds). The moment the page has finished inflating/decoding that
 * frame and is about to hand it to the picture, the difference is how long
 * the picture took: encode + transport + decode + whatever queue the page
 * held it in. With the host and the browser on the same clock (a local
 * session, or a CI run where both are on one machine) that difference is the
 * end-to-end latency; between two machines it is off by the clock skew, which
 * is why the reader reports the raw pair and lets the caller decide.
 *
 * The samples live in a ring buffer outside React: one per applied frame at
 * 60 fps is 60 numbers a second, and re-rendering anything for them would be
 * exactly the kind of work that shows up as the latency being measured.
 */
export interface FrameAgeSample {
  /** When the page applied the frame, `Date.now()` milliseconds. */
  atMs: number
  /** `atMs - captureUs / 1000`: capture to picture, milliseconds. */
  ageMs: number
}

export interface FrameAgeSnapshot {
  samples: FrameAgeSample[]
  /** Frames whose timestamp could not be used (clock skew, zero stamp). */
  ignored: number
}

/// At 60 fps this is about half a minute of history: long enough for a probe
/// run to compare two phases, short enough to stay a few tens of kilobytes.
const kMaxSamples = 2048

/// A difference this large is a clock step or a clock-domain mix-up, not a
/// frame delay. Dropping it keeps one bad sample from rewriting the report.
const kSaneSkewMs = 10_000

const samples: FrameAgeSample[] = []
let ignored = 0

/// Records one applied frame. `captureUs` is the host's `ts_us` for it.
export function noteFrameAge(atMs: number, captureUs: number): void {
  if (!Number.isFinite(atMs) || !Number.isFinite(captureUs) || captureUs <= 0) {
    ignored += 1
    return
  }
  const ageMs = atMs - captureUs / 1000
  if (!Number.isFinite(ageMs) || Math.abs(ageMs) > kSaneSkewMs) {
    ignored += 1
    return
  }
  samples.push({ atMs, ageMs })
  if (samples.length > kMaxSamples) samples.shift()
}

export function readFrameAges(): FrameAgeSnapshot {
  return { samples: samples.slice(), ignored }
}

export function resetFrameAges(): void {
  samples.length = 0
  ignored = 0
}

/// Installs the reader a probe evaluates with CDP:
///
///   window.__molinkFrameAges.read()   -> { samples: [{atMs, ageMs}], ignored }
///   window.__molinkFrameAges.reset()
///
/// It is a plain function on `window`, like the shell's key bridge: nothing
/// in the app calls it, and a page nobody probes pays only the buffer.
export function installFrameAgeProbe(): void {
  const target = window as unknown as {
    __molinkFrameAges?: {
      read: () => FrameAgeSnapshot
      reset: () => void
    }
  }
  target.__molinkFrameAges = {
    read: readFrameAges,
    reset: resetFrameAges,
  }
}
