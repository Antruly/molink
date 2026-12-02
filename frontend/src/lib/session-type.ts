/// Host desktop session reported by `/api/state` (`session_type`).
///
/// A Wayland host captures and injects through xdg-desktop-portal. When the
/// user has not granted it (no dialog answer, or screen sharing without
/// remote control), the core falls back to XWayland, which only reaches
/// XWayland applications. The UI says which half is missing instead of
/// letting it look like a broken feature.

export type SessionType = 'x11' | 'wayland' | 'unknown'

/// What the Wayland notice bar should explain:
///  * fallback: the portal was not granted, so capture and input are XWayland.
///  * input-only: capture is the portal, but remote control was not granted,
///    so the keyboard and mouse still only reach XWayland applications.
export type WaylandNoticeKind = 'fallback' | 'input-only'

/// Treats anything the core did not send (an older build) as unknown rather
/// than guessing.
export function normalizeSessionType(value: unknown): SessionType {
  return value === 'x11' || value === 'wayland' ? value : 'unknown'
}

/// Same one-shot dismissal convention as the update notice: the key holds
/// `1` once the user has closed the bar, and the bar never returns.
export const WAYLAND_NOTICE_DISMISS_KEY = 'molink.waylandNoticeDismissed'

/// The subset of localStorage needed here, so tests can pass a fake.
export interface PreferenceStorage {
  getItem(key: string): string | null
  setItem(key: string, value: string): void
}

function defaultStorage(): PreferenceStorage | null {
  try {
    if (typeof window !== 'undefined' && window.localStorage) {
      return window.localStorage
    }
  } catch {
    // Private windows and disabled storage behave like an unremembered choice.
  }
  return null
}

export function waylandNoticeDismissed(
  storage: PreferenceStorage | null = defaultStorage(),
): boolean {
  if (storage === null) return false
  try {
    return storage.getItem(WAYLAND_NOTICE_DISMISS_KEY) === '1'
  } catch {
    return false
  }
}

export function dismissWaylandNotice(
  storage: PreferenceStorage | null = defaultStorage(),
): void {
  if (storage === null) return
  try {
    storage.setItem(WAYLAND_NOTICE_DISMISS_KEY, '1')
  } catch {
    // Blocked storage is fine; the notice just reappears next launch.
  }
}

/// Which notice a Wayland host needs, or null when the portal is doing both
/// jobs. The backend names come from `/api/state` (`capture.backend` and
/// `input.backend`); an older core that does not report them is treated as the
/// XWayland fallback, which is what it is.
export function waylandNoticeKind(
  sessionType: unknown,
  captureBackend: unknown,
  inputBackend: unknown,
): WaylandNoticeKind | null {
  if (normalizeSessionType(sessionType) !== 'wayland') return null
  const capture = typeof captureBackend === 'string' ? captureBackend : ''
  if (!capture.startsWith('wayland')) return 'fallback'
  const input = typeof inputBackend === 'string' ? inputBackend : ''
  if (!input.startsWith('wayland')) return 'input-only'
  return null
}

/// A notice is shown for a Wayland host until the user closes it.
export function shouldShowWaylandNotice(
  kind: WaylandNoticeKind | null,
  dismissed: boolean,
): boolean {
  return kind !== null && !dismissed
}
