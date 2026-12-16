import { Loader2 } from 'lucide-react'
import { useEffect, useMemo, useRef } from 'react'
import { useTranslation } from 'react-i18next'
import { AppHeader } from './components/AppHeader'
import { AuthGate } from './components/AuthGate'
import { SimpleHomeView } from './components/simple/SimpleHomeView'
import { HostChatDock } from './components/HostChatDock'
import { Logo } from './components/Logo'
import { AccessRequestDialog } from './components/AccessRequestDialog'
import { PaneHost } from './components/PaneHost'
import { PaneTabPage } from './components/PaneTabPage'
import { ResizeFrame } from './components/ResizeFrame'
import { SessionView } from './components/SessionView'
import { normalizeSessionIntent, pageFeatures } from './lib/session-intent'
import { shellInfo } from './lib/shell'
import { SettingsPanel } from './components/SettingsPanel'
import { TitleBar } from './components/TitleBar'
import { useAppStore } from './store/app'

function BootSplash() {
  return (
    <div className="flex flex-1 items-center justify-center">
      <div className="flex items-center gap-3 text-muted">
        <Logo size={38} />
        <Loader2 size={18} className="animate-spin text-accent" />
      </div>
    </div>
  )
}

function PopoutFallback() {
  const { t } = useTranslation()
  return (
    <div className="grid flex-1 place-items-center px-6 text-center text-sm text-muted">
      {t('popout.noToken')}
    </div>
  )
}

export default function App() {
  const { t } = useTranslation()
  const theme = useAppStore((state) => state.theme)
  const authPhase = useAppStore((state) => state.authPhase)
  const activeTabId = useAppStore((state) => state.activeTabId)
  const tabs = useAppStore((state) => state.tabs)
  const boot = useAppStore((state) => state.boot)
  const refreshState = useAppStore((state) => state.refreshState)
  const touchActivity = useAppStore((state) => state.touchActivity)
  const createSession = useAppStore((state) => state.createSession)
  const immersive = useAppStore((state) => state.immersive)
  const created = useRef(false)

  const params = useMemo(() => new URLSearchParams(window.location.search), [])
  const popout = params.get('popout') === '1'
  // A dedicated tabbed window: the home window stays a connect form, and every
  // session opened from it lands here as a tab.
  const sessions = params.get('sessions') === '1'

  useEffect(() => {
    document.documentElement.dataset.theme = theme
    document
      .querySelector('meta[name="theme-color"]')
      ?.setAttribute('content', theme === 'dark' ? '#0b1012' : '#f4f7f7')
  }, [theme])

  useEffect(() => {
    void boot()
  }, [boot])

  useEffect(() => {
    const timer = window.setInterval(() => {
      if (!document.hidden) void refreshState()
    }, 3000)
    return () => window.clearInterval(timer)
  }, [refreshState])

  useEffect(() => {
    if (authPhase !== 'ready') return
    const timer = window.setInterval(() => {
      const state = useAppStore.getState()
      if (
        state.tabs.some(
          (tab) => tab.phase === 'live' || tab.phase === 'connecting',
        )
      ) {
        state.syncUiState()
      }
    }, 20000)
    return () => window.clearInterval(timer)
  }, [authPhase])

  // A WebView navigates to a dropped file, link or selection by default, which
  // replaces the whole UI with that document. Drops are only accepted inside
  // an explicit file-drop zone (the files panel); everywhere else they are
  // swallowed. Text drops are blocked too, so a stray drag cannot insert HTML
  // into the page.
  useEffect(() => {
    const inDropZone = (target: EventTarget | null) =>
      target instanceof Element && target.closest('[data-file-drop]') !== null
    const onDragOver = (event: DragEvent) => {
      if (inDropZone(event.target)) return
      event.preventDefault()
      if (event.dataTransfer) event.dataTransfer.dropEffect = 'none'
    }
    const onDrop = (event: DragEvent) => {
      if (inDropZone(event.target)) return
      event.preventDefault()
    }
    window.addEventListener('dragover', onDragOver)
    window.addEventListener('drop', onDrop)
    return () => {
      window.removeEventListener('dragover', onDragOver)
      window.removeEventListener('drop', onDrop)
    }
  }, [])

  useEffect(() => {
    if (authPhase !== 'ready') return
    let last = 0
    const onActivity = () => {
      const now = Date.now()
      if (now - last < 15000) return
      last = now
      touchActivity()
    }
    window.addEventListener('pointerdown', onActivity)
    window.addEventListener('keydown', onActivity)
    window.addEventListener('wheel', onActivity, { passive: true })
    return () => {
      window.removeEventListener('pointerdown', onActivity)
      window.removeEventListener('keydown', onActivity)
      window.removeEventListener('wheel', onActivity)
    }
  }, [authPhase, touchActivity])

  useEffect(() => {
    // A popout or session window only needs the remote connection parameters.
    // Waiting for the local UI to finish booting (and to pass its own auth
    // gate) made a remote popout show the local login page instead of the
    // session.
    if ((!popout && !sessions) || created.current) return
    created.current = true
    const token = params.get('token') ?? ''
    const relayParam = params.get('relay')
    const forceRelay =
      relayParam === '1' ? true : relayParam === '0' ? false : undefined
    // An empty token means "ask the host for approval" rather than a hard
    // failure; the core decides whether that flow is enabled.
    // `device` keeps the ID-server connection path the main window used; the
    // address/port in the URL is only the display fallback for older links.
    createSession(
      params.get('host') || '127.0.0.1',
      Number(params.get('port') ?? '28418'),
      token,
      params.get('label') ?? undefined,
      false,
      token === '',
      undefined,
      normalizeSessionIntent(params.get('intent')),
      params.get('device') ?? params.get('deviceId') ?? undefined,
      undefined,
      undefined,
      forceRelay,
    )
  }, [popout, sessions, createSession, params])

  // Later connections from the home window are posted here and become tabs;
  // nothing is reloaded, so an existing session keeps its picture.
  useEffect(() => {
    if (!sessions) return
    const onMessage = (event: MessageEvent) => {
      if (event.origin !== window.location.origin) return
      const data = event.data as {
        type?: string
        target?: {
          host?: string
          port?: number
          token?: string
          label?: string
          intent?: 'desktop' | 'files' | 'chat' | 'terminal'
          deviceId?: string
          forceRelay?: boolean
        }
      }
      if (
        data?.type !== 'molink:open-session' ||
        (!data.target?.host && !data.target?.deviceId)
      ) {
        return
      }
      const target = data.target
      const token = target.token ?? ''
      createSession(
        target.host || '127.0.0.1',
        Number(target.port ?? 28418),
        token,
        target.label,
        false,
        token.trim() === '',
        undefined,
        normalizeSessionIntent(target.intent),
        target.deviceId,
        undefined,
        undefined,
        target.forceRelay,
      )
    }
    window.addEventListener('message', onMessage)
    return () => window.removeEventListener('message', onMessage)
  }, [sessions, createSession])

  const ready = authPhase === 'ready'
  const active = tabs.find((tab) => tab.id === activeTabId) ?? null
  const showHome =
    !popout &&
    !sessions &&
    (activeTabId === 'home' || active === null || active.minimized)

  // One tab, one page. A desktop tab owns the canvas; a files/chat/terminal
  // tab renders its panel through PaneHost and never mounts SessionView.
  const renderTab = (tab: typeof active) => {
    if (!tab) return null
    return pageFeatures(tab.intent).canvas ? (
      <SessionView key={tab.id} tab={tab} popout={popout} />
    ) : (
      <PaneTabPage key={tab.id} tab={tab} />
    )
  }

  return (
    <div className="flex h-screen flex-col overflow-hidden bg-canvas text-ink">
      {immersive ? null : <TitleBar />}
      <ResizeFrame />
      <AccessRequestDialog />
      {/* Every pane lives here for its whole life, independent of tab switches
          and of the drawer that currently shows it. */}
      <PaneHost />

      {popout ? (
        <>
          <main className="flex min-h-0 flex-1 flex-col">
            {active ? renderTab(active) : <PopoutFallback />}
          </main>
        </>
      ) : sessions ? (
        <>
          {/* The native shell's TitleBar already carries the tab strip on its
              own row; a browser window has no such chrome and keeps AppHeader. */}
          {shellInfo.enabled && shellInfo.platform !== 'macos' ? null : (
            <AppHeader showHome={false} />
          )}
          <main className="flex min-h-0 flex-1 flex-col">
            {active ? (
              renderTab(active)
            ) : (
              <div className="grid flex-1 place-items-center text-sm text-muted">
                {t('tabs.home')}
              </div>
            )}
          </main>
          <SettingsPanel />
        </>
      ) : authPhase === 'booting' ? (
        <BootSplash />
      ) : !ready ? (
        <AuthGate />
      ) : (
        <>
          {popout || immersive ? null : <AppHeader showHome />}
          <main className="flex min-h-0 flex-1 flex-col">
            {popout ? (
              active ? (
                renderTab(active)
              ) : (
                <PopoutFallback />
              )
            ) : showHome ? (
              <div className="min-h-0 flex-1 overflow-y-auto">
                <SimpleHomeView />
              </div>
            ) : active ? (
              renderTab(active)
            ) : (
              <div className="grid flex-1 place-items-center text-sm text-muted">
                {t('tabs.home')}
              </div>
            )}
          </main>
          <SettingsPanel />
          {!popout && showHome ? <HostChatDock /> : null}
        </>
      )}
    </div>
  )
}
