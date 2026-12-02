import { shellInfo, windowAction } from './shell'

export interface SessionWindowTarget {
  host: string
  port: number
  token: string
  label?: string
  /// What the new window should render. Absent means a desktop session, so an
  /// older caller keeps the behaviour it always had.
  intent?: 'desktop' | 'files' | 'chat' | 'terminal'
}

export function sessionWindowUrl(target: SessionWindowTarget): string {
  const params = new URLSearchParams({
    popout: '1',
    host: target.host,
    port: String(target.port),
    token: target.token,
  })
  if (target.label) params.set('label', target.label)
  if (target.intent) params.set('intent', target.intent)
  const client = new URLSearchParams(window.location.search).get('client')
  if (client) params.set('client', client)
  if (shellInfo.enabled) {
    params.set('shell', '1')
    params.set('platform', shellInfo.platform)
  }
  return `${window.location.pathname}?${params.toString()}`
}

/// Opens a session in its own window. In a native shell the window is created
/// by the shell; a null handle from WebKit is not a failure there.
export function openSessionWindow(target: SessionWindowTarget): boolean {
  const handle = window.open(
    sessionWindowUrl(target),
    '_blank',
    'popup=yes,width=1280,height=820',
  )
  return shellInfo.enabled || handle !== null
}

/// True inside the dedicated tabbed session window. The window chrome uses it
/// to put the tab strip on the title-bar row instead of adding a second row.
export function isSessionsWindow(): boolean {
  return (
    new URLSearchParams(window.location.search).get('sessions') === '1'
  )
}

/// Brings the window that opened this session window back to the front, so a
/// new connection can be started without hunting for it.
export function focusMainWindow(): boolean {
  const opener = window.opener as Window | null
  if (opener === null || opener.closed) return false
  try {
    opener.focus()
    return true
  } catch {
    return false
  }
}

/// Closes the session window itself: the shell handles it natively, a browser
/// popup can close itself because a script opened it.
export function closeSessionWindow() {
  if (shellInfo.enabled) windowAction('close')
  else window.close()
}

/// A dedicated tabbed session window: the first session opens it, later
/// sessions are posted into it as new tabs. Keeping sessions out of the home
/// window leaves that window with nothing but the connect form.
let sessionsWindow: Window | null = null

export function sessionsWindowUrl(target: SessionWindowTarget): string {
  const url = new URL(window.location.href)
  url.search = ''
  url.searchParams.set('sessions', '1')
  url.searchParams.set('host', target.host)
  url.searchParams.set('port', String(target.port))
  url.searchParams.set('token', target.token)
  if (target.label) url.searchParams.set('label', target.label)
  if (target.intent) url.searchParams.set('intent', target.intent)
  const client = new URLSearchParams(window.location.search).get('client')
  if (client) url.searchParams.set('client', client)
  if (shellInfo.enabled) {
    url.searchParams.set('shell', '1')
    url.searchParams.set('platform', shellInfo.platform)
  }
  return `${url.pathname}?${url.searchParams.toString()}`
}

/// Opens (or reuses) the session window and returns false only when the
/// browser blocked the popup, so the caller can fall back to a tab.
export function openSessionsWindow(target: SessionWindowTarget): boolean {
  const handle = window.open(
    sessionsWindowUrl(target),
    'molink-sessions',
    'popup=yes,width=1280,height=820',
  )
  if (handle) sessionsWindow = handle
  return shellInfo.enabled || handle !== null
}

/// Adds one session to the already open session window. Falls back to opening
/// the window when it was closed or the browser dropped the reference (for
/// example after a reload of this page).
export function addSessionToWindow(target: SessionWindowTarget): boolean {
  if (sessionsWindow && !sessionsWindow.closed) {
    sessionsWindow.postMessage(
      { type: 'molink:open-session', target },
      window.location.origin,
    )
    sessionsWindow.focus()
    return true
  }
  return openSessionsWindow(target)
}

/// The first connection of a run is opened as its own window; later
/// connections become tabs.
export function claimFirstWindow(): boolean {
  try {
    if (window.sessionStorage.getItem('molink.firstWindow') === '1') {
      return false
    }
    window.sessionStorage.setItem('molink.firstWindow', '1')
    return true
  } catch {
    return false
  }
}
