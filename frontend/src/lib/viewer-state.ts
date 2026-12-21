/**
 * The viewer's single connection/picture state.
 *
 * "No new picture" is never an error: empty frames, a stream waiting for its
 * next keyframe, a tile <-> video epoch hand-over, host backpressure or a host
 * that paused capture all keep the last picture on screen and move the
 * connected state to `waiting`. Only the transport (handshake timeout,
 * close/error, or 10 s with no inbound traffic at all, heartbeat included)
 * can move to `disconnected`.
 *
 * The low-frame-rate watermark is measured from the last real picture frame
 * (`notePicture`), not from when `waiting` began: a stream of empty heartbeat
 * frames between two pictures must not reset the clock.
 */

export type DisconnectReason = 'connect_timeout' | 'closed' | 'heartbeat'

export type ViewerActivity = 'waiting' | 'playing'

export type ViewerWaitingReason =
  | 'empty'
  | 'keyframe'
  | 'gap'
  | 'reorder'
  | 'epoch'
  | 'stream-gap'
  | 'dropped'
  | 'no-picture'

export type ViewerState =
  | { phase: 'idle' }
  | { phase: 'connecting' }
  | {
      phase: 'connected'
      activity: ViewerActivity
      waitingReason: ViewerWaitingReason | ''
      watermark: boolean
      /** Page-clock ms of the last real picture frame, null before connect. */
      lastFrameAtMs: number | null
    }
  | { phase: 'disconnected'; reason: DisconnectReason; detail: string }

/// A live session that hears nothing from the host for this long is gone.
/// Any inbound control message, frame or pong resets the clock.
export const kHeartbeatTimeoutMs = 10_000

/// How long after the last real picture the connected state moves from
/// `playing` to `waiting`. Short enough to show the change during a paused
/// host, long enough not to flicker on normal frame pacing.
export const kNoNewFrameWaitMs = 1_500

/// How long without a real picture frame before the slow-sampling watermark
/// appears. Empty "nothing new" heartbeats do not count as pictures.
export const kSlowFrameWatermarkMs = 5_000

/// Exact zh-CN copy required on the picture after the watermark threshold.
export const kSlowFrameWatermarkText = '对方采样性能过低，建议降低画质或帧率'

export function shouldShowSlowFrameWatermark(
  lastFrameAtMs: number | null,
  nowMs: number,
  thresholdMs: number = kSlowFrameWatermarkMs,
): boolean {
  if (lastFrameAtMs === null || !Number.isFinite(lastFrameAtMs)) return false
  if (!Number.isFinite(nowMs)) return false
  return nowMs - lastFrameAtMs >= thresholdMs
}

export function heartbeatExpired(
  lastInboundAtMs: number | null,
  nowMs: number,
  timeoutMs: number = kHeartbeatTimeoutMs,
): boolean {
  if (lastInboundAtMs === null || !Number.isFinite(lastInboundAtMs)) {
    return false
  }
  if (!Number.isFinite(nowMs)) return false
  return nowMs - lastInboundAtMs >= timeoutMs
}

function sameViewerState(left: ViewerState, right: ViewerState): boolean {
  if (left.phase !== right.phase) return false
  if (left.phase === 'connected' && right.phase === 'connected') {
    return (
      left.activity === right.activity &&
      left.waitingReason === right.waitingReason &&
      left.watermark === right.watermark &&
      left.lastFrameAtMs === right.lastFrameAtMs
    )
  }
  if (left.phase === 'disconnected' && right.phase === 'disconnected') {
    return left.reason === right.reason && left.detail === right.detail
  }
  return true
}

/// Pure, clock-injected state machine behind the viewer's status.
export class ViewerStateTracker {
  private current: ViewerState = { phase: 'idle' }
  private lastFrameAtMs: number | null = null
  private lastInboundAtMs: number | null = null
  private onChange: ((state: ViewerState) => void) | null

  constructor(onChange?: (state: ViewerState) => void) {
    this.onChange = onChange ?? null
  }

  setOnChange(onChange: ((state: ViewerState) => void) | null): void {
    this.onChange = onChange
  }

  get state(): ViewerState {
    return this.current
  }

  /// Page-clock time of the last real picture frame (not an empty heartbeat).
  get lastFrameAt(): number | null {
    return this.lastFrameAtMs
  }

  /// Page-clock time any inbound message last arrived.
  get lastInboundAt(): number | null {
    return this.lastInboundAtMs
  }

  private set(next: ViewerState): void {
    if (sameViewerState(this.current, next)) return
    this.current = next
    this.onChange?.(next)
  }

  startConnecting(nowMs: number): void {
    this.lastFrameAtMs = null
    this.lastInboundAtMs = nowMs
    this.set({ phase: 'connecting' })
  }

  /// The host accepted the session. The picture is still "waiting" until the
  /// first real frame is painted; the watermark clock starts now so a host
  /// that never delivers a picture still shows the watermark after 5 s.
  connected(nowMs: number): void {
    if (this.lastFrameAtMs === null) this.lastFrameAtMs = nowMs
    this.lastInboundAtMs = nowMs
    this.set({
      phase: 'connected',
      activity: 'waiting',
      waitingReason: 'no-picture',
      watermark: shouldShowSlowFrameWatermark(this.lastFrameAtMs, nowMs),
      lastFrameAtMs: this.lastFrameAtMs,
    })
  }

  /// Any inbound message (including a no-tiles empty frame) proves the link is
  /// alive and resets the heartbeat timeout. It does not move the picture
  /// clock.
  noteInbound(nowMs: number): void {
    this.lastInboundAtMs = nowMs
  }

  /// A real picture frame was painted: playing, watermark cleared, and the
  /// 5 s watermark clock restarts from this arrival.
  notePicture(nowMs: number): void {
    this.lastFrameAtMs = nowMs
    if (this.current.phase !== 'connected') return
    this.set({
      ...this.current,
      activity: 'playing',
      waitingReason: '',
      watermark: false,
      lastFrameAtMs: nowMs,
    })
  }

  /// A frame arrived but painted nothing (empty heartbeat, missing keyframe,
  /// reorder gap, epoch hand-over, host backpressure). Stay connected and
  /// waiting; the last picture and lastFrameAt are preserved.
  noteWaiting(
    nowMs: number,
    reason: ViewerWaitingReason = 'no-picture',
  ): void {
    if (this.current.phase !== 'connected') return
    this.set({
      ...this.current,
      activity: 'waiting',
      waitingReason: reason,
      watermark: shouldShowSlowFrameWatermark(this.lastFrameAtMs, nowMs),
    })
  }

  /// Called when the 5 s deadline after the last picture expires.
  noteWatermarkDeadline(nowMs: number): void {
    if (this.current.phase !== 'connected') return
    if (!shouldShowSlowFrameWatermark(this.lastFrameAtMs, nowMs)) return
    if (this.current.watermark && this.current.activity === 'waiting') return
    this.set({
      ...this.current,
      activity: 'waiting',
      waitingReason: this.current.waitingReason || 'no-picture',
      watermark: true,
    })
  }

  heartbeatTimedOut(nowMs: number): boolean {
    if (this.current.phase !== 'connected') return false
    return heartbeatExpired(this.lastInboundAtMs, nowMs)
  }

  /// Moves to disconnected with the explicit cause. Keeps the picture state
  /// out of the state machine; the page shows its last frame until cleanup.
  disconnect(reason: DisconnectReason, detail = ''): void {
    this.set({ phase: 'disconnected', reason, detail })
  }

  /// stopSession()/cleanup(): back to the idle home state.
  idle(): void {
    this.lastFrameAtMs = null
    this.lastInboundAtMs = null
    this.set({ phase: 'idle' })
  }
}
