import { shellInfo } from './shell'

export interface SessionWindowTarget {
  host: string
  port: number
  token: string
  label?: string
  /// What the new window should render. Absent means a desktop session, so an
  /// older caller keeps the behaviour it always had.
  intent?: 'desktop' | 'files' | 'chat' | 'terminal'
  /// Device-ID target. A session opened from a directory/ID result must go
  /// through the same ID-server resolution as the main window instead of
  /// falling back to the address:port the directory returned.
  deviceId?: string
  /// Mirror the main window's force-relay choice so the new window (and every
  /// reconnect it performs) keeps the same transport policy.
  forceRelay?: boolean
}

function setTargetParams(params: URLSearchParams, target: SessionWindowTarget) {
  if (target.deviceId) params.set('device', target.deviceId)
  if (target.forceRelay !== undefined) {
    params.set('relay', target.forceRelay ? '1' : '0')
  }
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
  setTargetParams(params, target)
  const client = new URLSearchParams(window.location.search).get('client')
  if (client) params.set('client', client)
  const termFont = new URLSearchParams(window.location.search).get('termFont')
  if (termFont) params.set('termFont', termFont)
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
  setTargetParams(url.searchParams, target)
  const client = new URLSearchParams(window.location.search).get('client')
  if (client) url.searchParams.set('client', client)
  const termFont = new URLSearchParams(window.location.search).get('termFont')
  if (termFont) url.searchParams.set('termFont', termFont)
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
