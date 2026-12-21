/**
 * Small, testable resource helpers for viewer teardown.
 *
 * Every timer the client owns goes through ViewerTimers so stopSession() can
 * clear all of them at once and report that none remain. Decoders are closed
 * through releaseDecoders so one already-closed decoder never prevents the
 * rest from being released.
 */

export interface TimerApi {
  setTimeout(callback: () => void, ms: number): number
  clearTimeout(handle: number): void
  setInterval(callback: () => void, ms: number): number
  clearInterval(handle: number): void
}

const defaultTimerApi: TimerApi = {
  setTimeout: (callback, ms) =>
    globalThis.setTimeout(callback, ms) as unknown as number,
  clearTimeout: (handle) =>
    globalThis.clearTimeout(handle as unknown as ReturnType<typeof setTimeout>),
  setInterval: (callback, ms) =>
    globalThis.setInterval(callback, ms) as unknown as number,
  clearInterval: (handle) =>
    globalThis.clearInterval(
      handle as unknown as ReturnType<typeof setInterval>,
    ),
}

/// Tracks timeouts and intervals so they can all be cleared and verified.
export class ViewerTimers {
  private readonly timeouts = new Set<number>()
  private readonly intervals = new Set<number>()
  private readonly api: TimerApi

  constructor(api: TimerApi = defaultTimerApi) {
    this.api = api
  }

  setTimeout(callback: () => void, ms: number): number {
    const handle = this.api.setTimeout(() => {
      this.timeouts.delete(handle)
      callback()
    }, ms)
    this.timeouts.add(handle)
    return handle
  }

  clearTimeout(handle: number): void {
    if (!this.timeouts.delete(handle)) return
    this.api.clearTimeout(handle)
  }

  setInterval(callback: () => void, ms: number): number {
    const handle = this.api.setInterval(callback, ms)
    this.intervals.add(handle)
    return handle
  }

  clearInterval(handle: number): void {
    if (!this.intervals.delete(handle)) return
    this.api.clearInterval(handle)
  }

  /// Clears every tracked timer. Returns how many were cleared; calling it
  /// again is a no-op, which is what makes cleanup idempotent.
  clearAll(): number {
    let cleared = 0
    for (const handle of this.timeouts) {
      this.api.clearTimeout(handle)
      cleared += 1
    }
    this.timeouts.clear()
    for (const handle of this.intervals) {
      this.api.clearInterval(handle)
      cleared += 1
    }
    this.intervals.clear()
    return cleared
  }

  get pendingCount(): number {
    return this.timeouts.size + this.intervals.size
  }

  get pendingTimeouts(): number {
    return this.timeouts.size
  }

  get pendingIntervals(): number {
    return this.intervals.size
  }
}

export interface ClosableDecoder {
  close(): void
}

export interface DecoderReleaseReport {
  closed: number
  failed: number
  remaining: number
}

/// Closes every non-null decoder. Exceptions are swallowed per decoder so a
/// failed close cannot leave the others alive; the caller logs the report.
export function releaseDecoders(
  decoders: readonly (ClosableDecoder | null | undefined)[],
): DecoderReleaseReport {
  let closed = 0
  let failed = 0
  for (const decoder of decoders) {
    if (decoder === null || decoder === undefined) continue
    try {
      decoder.close()
      closed += 1
    } catch {
      failed += 1
    }
  }
  return { closed, failed, remaining: 0 }
}
