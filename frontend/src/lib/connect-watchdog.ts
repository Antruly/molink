/// Connect deadlines. A socket that never receives a welcome is not a slow
/// session: the host is offline, the port is filtered, or the code was already
/// spent. Showing "等待第一帧…" forever hides all three, so the connect fails
/// loudly with a reason instead.
export const kHandshakeDeadlineMs = 12000

/// Once the local core reports `relay-progress` (the relay endpoint accepted
/// our join and the two sides are pairing), the wait is no longer a dead
/// socket: give the peer up to 45 seconds to attach.
export const kRelayJoinDeadlineMs = 45000

/// A welcome without a single picture is just as useless: the host may be
/// locked on the Winlogon desktop, busy, or not allowed to capture.
export const kFirstFrameDeadlineMs = 12000

export type WatchdogKind = 'handshake' | 'first-frame'

export const kWatchdogMessages: Record<WatchdogKind, string> = {
  handshake:
    '主机 12 秒没有响应：请确认地址/端口可达、防火墙放通，或验证码是否已被用完',
  'first-frame':
    '已连上主机但 12 秒没有画面：主机可能已锁屏、未允许采集，或正忙',
}

/// What to show when a deadline expires. For the first frame the host may know
/// why no picture is coming -- capture turned off in the settings, a refused
/// screen-recording grant, a portal that said no -- and it says so in the
/// welcome. That reason replaces the guess; an empty note keeps it.
export function watchdogMessage(kind: WatchdogKind, hostNote = ''): string {
  const base = kWatchdogMessages[kind]
  if (kind !== 'first-frame') return base
  const note = hostNote.trim()
  if (note === '') return base
  return `已连上主机但 12 秒没有画面：${note}`
}

interface TimerApi {
  set: (callback: () => void, ms: number) => unknown
  clear: (handle: unknown) => void
}

const defaultTimers: TimerApi = {
  set: (callback, ms) => setTimeout(callback, ms),
  clear: (handle) => clearTimeout(handle as ReturnType<typeof setTimeout>),
}

/// Two-stage connect watchdog: the handshake must produce a welcome, and a
/// desktop session must produce one picture. Either deadline expiring reports
/// through onExpire exactly once.
export class ConnectWatchdog {
  private handshakeHandle: unknown = null
  private firstFrameHandle: unknown = null
  private painted = false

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
    this.painted = false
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

  /// Called once the welcome arrives: the handshake half is done. A desktop
  /// session then waits for one picture; a files/chat/terminal session has no
  /// picture to wait for, so its first-frame half stays off -- otherwise the
  /// handshake timer would still be armed and fail the session twelve seconds
  /// after a perfectly good welcome.
  noteWelcome(expectFrame: boolean, ms: number = kFirstFrameDeadlineMs): void {
    this.disarmHandshake()
    this.disarmFirstFrame()
    if (!expectFrame) return
    this.firstFrameHandle = this.timers.set(() => {
      this.firstFrameHandle = null
      if (this.painted) return
      this.onExpire('first-frame')
    }, ms)
  }

  /// The first painted frame satisfies the session; later frames ignore this.
  noteFrame(): void {
    this.painted = true
    this.disarmFirstFrame()
  }

  clear(): void {
    this.disarmHandshake()
    this.disarmFirstFrame()
  }

  private disarmHandshake(): void {
    if (this.handshakeHandle !== null) {
      this.timers.clear(this.handshakeHandle)
      this.handshakeHandle = null
    }
  }

  private disarmFirstFrame(): void {
    if (this.firstFrameHandle !== null) {
      this.timers.clear(this.firstFrameHandle)
      this.firstFrameHandle = null
    }
  }
}
