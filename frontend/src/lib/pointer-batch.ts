/// Pointer input batching shared by the remote surface and its tests.
///
/// A mouse can report hundreds of moves a second, and the host does not need
/// most of them: one position per animation frame is what the picture can
/// actually show. Forwarding every event as its own message put a burst of
/// JSON in front of the video frames during a drag, which the user sees as
/// the remote picture freezing or the session dropping.
///
/// The rules here are:
///  * moves are coalesced; only the newest position of a frame is sent;
///  * a press is sent immediately, at the position it happened, together
///    with the button event (the host must never see a stale press point);
///  * a release is sent immediately and first flushes the last position, so
///    a drop lands where the pointer was when the user let go;
///  * every queued frame can be cancelled, so no move can arrive after the
///    release that ended the gesture.
///
/// The clock is injected so the tests can drive frames explicitly.

import type { PicturePoint } from './pointer'

export type PointerInput =
  | { k: 'move'; x: number; y: number }
  | { k: 'button'; button: number; down: boolean }

/// The two scheduling primitives the queue needs. The browser passes
/// `requestAnimationFrame`/`cancelAnimationFrame`; tests pass a manual clock.
export interface FrameClock {
  request(callback: () => void): number
  cancel(handle: number): void
}

export class PointerInputQueue {
  private pending: PicturePoint | null = null
  private frame: number | null = null
  private closed = false
  private readonly send: (events: PointerInput[]) => void
  private readonly clock: FrameClock

  constructor(
    send: (events: PointerInput[]) => void,
    clock: FrameClock,
  ) {
    this.send = send
    this.clock = clock
  }

  /// Queues @p point for the next frame. Several calls in one frame collapse
  /// to the last one; the previous position is never sent.
  move(point: PicturePoint): void {
    if (this.closed) return
    this.pending = { x: point.x, y: point.y }
    if (this.frame !== null) return
    this.frame = this.clock.request(() => {
      this.frame = null
      this.flush()
    })
  }

  /// Sends a press now. The queued hover move is dropped: it describes where
  /// the pointer was before the click, and letting it run after the button
  /// went down would move the remote press point.
  press(point: PicturePoint, button: number | null): void {
    if (this.closed) return
    this.cancelFrame()
    this.pending = null
    const events: PointerInput[] = [{ k: 'move', x: point.x, y: point.y }]
    if (button !== null) {
      events.push({ k: 'button', button, down: true })
    }
    this.send(events)
  }

  /// Releases @p buttons now. The last queued position goes first (a drag
  /// ends where the pointer stopped), then every button is lifted. An empty
  /// iteration sends only the pending move; with neither, nothing is sent,
  /// so the pointerup and lost-capture paths can both call it safely.
  release(buttons: Iterable<number>): void {
    if (this.closed) return
    this.cancelFrame()
    const events: PointerInput[] = []
    const point = this.pending
    this.pending = null
    if (point !== null) events.push({ k: 'move', x: point.x, y: point.y })
    for (const button of buttons) {
      events.push({ k: 'button', button, down: false })
    }
    if (events.length > 0) this.send(events)
  }

  /// Sends the queued position without waiting for the next frame. The frame
  /// callback also calls this, so there is no second copy anywhere.
  flush(): void {
    const point = this.pending
    this.pending = null
    if (point === null) return
    this.send([{ k: 'move', x: point.x, y: point.y }])
  }

  /// Cancels the queued frame and forgets the pending position. Called on
  /// unmount so a callback cannot send after the session is gone.
  close(): void {
    this.closed = true
    this.cancelFrame()
    this.pending = null
  }

  get isClosed(): boolean {
    return this.closed
  }

  private cancelFrame(): void {
    if (this.frame === null) return
    this.clock.cancel(this.frame)
    this.frame = null
  }
}
