/// Session-lifecycle notifications for the Android shell.
///
/// The shell keeps a foreground service alive for the whole session, and it
/// only learns that the session is over from the page. Three events travel
/// through `window.MolinkSession` (Kotlin `MolinkSessionBridge`):
///
///   ended(reason) — the page gave up for good. Rust-style reasons:
///                   `close` (host closed deliberately), `unauthorized`
///                   (wrong code / locked / denied), `gave_up` (reconnects
///                   exhausted) and `user` (the user closed the session).
///   hostName(name) — the host's `device_name` from `welcome`, used to label
///                    the recent-host list.
///
/// A transient disconnect never reaches this module: the page retries quietly,
/// and only the terminal paths above call [ShellSessionNotifier.notifyEnded].
/// Everything is a no-op in a plain browser, so the desktop page is unchanged.

export const SHELL_SESSION_END_REASONS = [
  'close',
  'unauthorized',
  'gave_up',
  'user',
] as const

export type ShellSessionEndReason = (typeof SHELL_SESSION_END_REASONS)[number]

export interface MolinkSessionBridge {
  ended(reason: string): void
  hostName(name: string): void
}

interface SessionHolder {
  MolinkSession?: Partial<MolinkSessionBridge>
}

/// Keeps only the exact wire values; anything else is not a reason the shell
/// knows how to show, and a malformed call must not stop the service.
export function normalizeShellEndReason(raw: unknown): ShellSessionEndReason | null {
  if (typeof raw !== 'string') return null
  const value = raw.trim().toLowerCase()
  for (const reason of SHELL_SESSION_END_REASONS) {
    if (reason === value) return reason
  }
  return null
}

/// The Android shell's bridge, or null in a plain browser / desktop shell.
export function nativeSessionBridge(target?: unknown): MolinkSessionBridge | null {
  const holder =
    target !== undefined
      ? (target as SessionHolder)
      : typeof window === 'undefined'
        ? undefined
        : (window as unknown as SessionHolder)
  const candidate = holder?.MolinkSession
  if (
    candidate === undefined ||
    typeof candidate.ended !== 'function' ||
    typeof candidate.hostName !== 'function'
  ) {
    return null
  }
  return candidate as MolinkSessionBridge
}

/// One notifier per page: the shell is stopped once, the recent-host label is
/// written once per distinct name. `target` is injectable for the JVM tests.
export class ShellSessionNotifier {
  private ended = false
  private lastName = ''
  private readonly target: () => unknown

  constructor(
    target: () => unknown = () =>
      typeof window === 'undefined' ? undefined : window,
  ) {
    this.target = target
  }

  /// Tells the shell the session is over. Returns the reason that was sent,
  /// or null when the bridge is absent, the reason is unknown, or the shell
  /// was already told (a second close event must not stop the service again).
  notifyEnded(rawReason: unknown): ShellSessionEndReason | null {
    if (this.ended) return null
    const reason = normalizeShellEndReason(rawReason)
    if (reason === null) return null
    const bridge = nativeSessionBridge(this.target())
    if (bridge === null) return null
    this.ended = true
    try {
      bridge.ended(reason)
    } catch {
      // The document is going away; nothing left to notify.
    }
    return reason
  }

  /// Reports the host's device name once. Blank names are not written: the
  /// store must keep whatever label it already has, and an empty row title
  /// would replace the address with nothing.
  notifyHostName(rawName: unknown): string | null {
    if (typeof rawName !== 'string') return null
    const name = rawName.trim()
    if (name === '' || name === this.lastName) return null
    const bridge = nativeSessionBridge(this.target())
    if (bridge === null) return null
    this.lastName = name
    try {
      bridge.hostName(name)
    } catch {
      // Same as above; the page may already be unloading.
    }
    return name
  }

  get hasEnded(): boolean {
    return this.ended
  }

  /// A welcome means a new live session (the first one, or a reconnect after
  /// the page gave up). Re-arm the one-shot end notification so this session
  /// can release the shell when it really ends too.
  markLive(): void {
    this.ended = false
  }
}

/// The page's shared notifier. All tabs share one shell window, so one session
/// ending is enough to release the foreground service.
export const shellSession = new ShellSessionNotifier()
