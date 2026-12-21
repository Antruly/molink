/// Connect deadline. A socket that never receives a welcome is not a slow
/// session: the host is offline, the port is filtered, or the code was already
/// spent. Showing "connecting" forever hides all three, so the connect fails
/// with disconnected(reason=connect_timeout) and a retry entry.
///
/// Once a welcome arrives, waiting for a picture is normal: a paused host,
/// lock screen, encoder switch or slow keyframe all take arbitrary time. The
/// first-frame timer that used to fail the session after 12 s is gone; the
/// 5 s slow-frame watermark and the 10 s heartbeat timeout (viewer-state.ts)
/// describe those states instead.
export const kHandshakeDeadlineMs = 12000

/// Once the local core reports `relay-progress` (the relay endpoint accepted
/// our join and the two sides are pairing), the wait is no longer a dead
/// socket: give the peer up to 45 seconds to attach.
export const kRelayJoinDeadlineMs = 45000

export type WatchdogKind = 'handshake'

export const kWatchdogMessages: Record<WatchdogKind, string> = {
  handshake:
    '主机 12 秒没有响应：请确认地址/端口可达、防火墙放通，或验证码是否已被用完',
}

/// What to show when the handshake deadline expires.
export function watchdogMessage(kind: WatchdogKind): string {
  return kWatchdogMessages[kind]
}

interface TimerApi {
  set: (callback: () => void, ms: number) => unknown
  clear: (handle: unknown) => void
}

const defaultTimers: TimerApi = {
  set: (callback, ms) => setTimeout(callback, ms),
  clear: (handle) => clearTimeout(handle as ReturnType<typeof setTimeout>),
}

/// Connect watchdog: only the handshake (welcome) has a deadline. Once the
/// welcome arrives the timer is disarmed; a missing picture never fails the
/// session.
export class ConnectWatchdog {
  private handshakeHandle: unknown = null

  private readonly onExpire: (kind: WatchdogKind) => void
  private readonly timers: TimerApi

  constructor(
    onExpire: (kind: WatchdogKind) => void,
    timers: TimerApi = defaultTimers,
  ) {
    this.onExpire = onExpire
    this.timers = timers
  }

  reset(): void {
    this.clear()
  }

  armHandshake(ms: number = kHandshakeDeadlineMs): void {
    this.disarmHandshake()
    this.handshakeHandle = this.timers.set(() => {
      this.handshakeHandle = null
      this.onExpire('handshake')
    }, ms)
  }

  /// Relay pairing is bidirectional: the endpoint acknowledged this side, so
  /// extend the handshake window instead of treating the wait as a dead host.
  /// Only an armed handshake is extended; after welcome the deadline is gone.
  noteRelayProgress(ms: number = kRelayJoinDeadlineMs): void {
    if (this.handshakeHandle === null) return
    this.armHandshake(ms)
  }

  /// Called once the welcome arrives: the only deadline is satisfied.
  noteWelcome(): void {
    this.disarmHandshake()
  }

  /// Kept for the caller's first-picture path; no deadline is armed.
  noteFrame(): void {
    this.disarmHandshake()
  }

  clear(): void {
    this.disarmHandshake()
  }

  private disarmHandshake(): void {
    if (this.handshakeHandle !== null) {
      this.timers.clear(this.handshakeHandle)
      this.handshakeHandle = null
    }
  }
}
