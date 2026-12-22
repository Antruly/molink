/// How long a host "stream-gap" notice explains a missing frame. The host
/// sends one (at most every 500 ms) when its own send queue refuses a frame.
/// Within this window video probes are suppressed; nothing here ever
/// disconnects or reconnects the viewer.
export const kBackpressureGapFreshMs = 2000

export interface P2pVideoHealth {
  now: number
  transportPath: string
  /** When the current stream keyframe wait started, 0 when not waiting. */
  streamKeyframeWaitStarted: number
  /** Last host stream-gap (reason=backpressure) notice, 0 when none. */
  lastBackpressureGapAt: number
  /** When a frame last arrived on the wire. */
  lastFrameResponseAt: number
  /** When the current video probe was sent, 0 before the first probe. */
  videoProbeAt: number
  /** How long a quiet link waits before the first probe. */
  keyframeWaitMs: number
  /** Minimum gap between probes. */
  probeIntervalMs: number
}

export type P2pVideoAction = 'none' | 'probe'
export type P2pVideoReason = ''

export interface P2pVideoAssessment {
  action: P2pVideoAction
  reason: P2pVideoReason
}

/// Decides whether a quiet P2P path should send a harmless video probe.
///
/// There is deliberately no fallback/reconnect action: a host that paused
/// capture, switched encoder or is waiting for a keyframe sends no pictures
/// while its control channel is perfectly alive. Reconnecting on "no frames"
/// turned every paused capture into a reconnect loop. The viewer stays in
/// connected.waiting until the host produces a picture again; only transport
/// close/error or kHeartbeatTimeoutMs of total inbound silence disconnects.
export function assessP2pVideo(health: P2pVideoHealth): P2pVideoAssessment {
  if (health.transportPath !== 'p2p') {
    return { action: 'none', reason: '' }
  }
  const backpressureFresh =
    health.lastBackpressureGapAt !== 0 &&
    health.now - health.lastBackpressureGapAt <= kBackpressureGapFreshMs
  if (backpressureFresh) {
    return { action: 'none', reason: '' }
  }
  if (health.now - health.lastFrameResponseAt < health.keyframeWaitMs) {
    return { action: 'none', reason: '' }
  }
  if (health.videoProbeAt === 0) {
    return { action: 'probe', reason: '' }
  }
  return health.now - health.videoProbeAt >= health.probeIntervalMs
    ? { action: 'probe', reason: '' }
    : { action: 'none', reason: '' }
}
