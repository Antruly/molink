/// Relative pointer input for a locked pointer.
///
/// A pointer-locked page never sees a position: the pointer stops at the window
/// edge and the page only learns how far it *would* have gone. The host has a
/// word for that (`k: "rel"`), and it takes the displacement normalized to the
/// captured picture — `1.0` is the full width or height — so the page divides
/// the browser's pixels by the rectangle it painted the picture into.
///
/// Moves arrive several times per frame and unlike absolute positions they must
/// be **summed**, not collapsed: the newest position of a frame is the only one
/// worth sending, but every pixel of a relative move is part of the motion.
/// One event per frame keeps a fast drag from queueing a message per browser
/// event ahead of the video.
///
/// The clock is injected so the tests can drive frames explicitly.

export type RelativeInput = { k: 'rel'; dx: number; dy: number }

export interface FrameClock {
  request(callback: () => void): number
  cancel(handle: number): void
}

/// Sub-pixel resolution: a 4K picture is 1/3840 ≈ 0.00026 of its width, and
/// five decimals keep two more digits than that, so rounding per frame cannot
/// be seen as a slowly drifting cursor.
const DECIMALS = 1e5

export class RelativeInputQueue {
  private dx = 0
  private dy = 0
  private frame: number | null = null
  private closed = false
  private readonly send: (events: RelativeInput[]) => void
  private readonly clock: FrameClock

  constructor(
    send: (events: RelativeInput[]) => void,
    clock: FrameClock,
  ) {
    this.send = send
    this.clock = clock
  }

  get isClosed(): boolean {
    return this.closed
  }

  /// Adds one browser move, in normalized picture units. A frame that adds up
  /// to zero (the pointer went right then back) sends nothing.
  move(dx: number, dy: number): void {
    if (this.closed) return
    if (!Number.isFinite(dx) || !Number.isFinite(dy)) return
    if (dx === 0 && dy === 0) return
    this.dx += dx
    this.dy += dy
    if (this.frame !== null) return
    this.frame = this.clock.request(() => {
      this.frame = null
      this.flush()
    })
  }

  /// Sends whatever has accumulated, as one event. Public so a gesture that is
  /// ending (a button press, leaving pointer lock) can land the last motion
  /// before it.
  ///
  /// Only what went on the wire is subtracted, so a motion too small to
  /// resolve waits for the next frame instead of being rounded away every
  /// frame: a slow drag at 60 fps would otherwise never move the remote
  /// pointer at all.
  flush(): void {
    if (this.closed) return
    this.cancelFrame()
    const dx = Math.round(this.dx * DECIMALS) / DECIMALS
    const dy = Math.round(this.dy * DECIMALS) / DECIMALS
    if (dx === 0 && dy === 0) return
    this.dx -= dx
    this.dy -= dy
    this.send([{ k: 'rel', dx, dy }])
  }

  /// Drops the pending motion and refuses further moves until a new queue is
  /// made. Called when pointer lock ends: the frames after the release belong
  /// to the local pointer, not the remote one.
  close(): void {
    this.cancelFrame()
    this.dx = 0
    this.dy = 0
    this.closed = true
  }

  private cancelFrame(): void {
    if (this.frame === null) return
    this.clock.cancel(this.frame)
    this.frame = null
  }
}
