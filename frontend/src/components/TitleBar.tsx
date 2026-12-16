import { Maximize2, Minimize2, Minus, X } from 'lucide-react'
import {
  useEffect,
  useRef,
  useState,
  type MouseEvent as ReactMouseEvent,
  type PointerEvent as ReactPointerEvent,
  type ReactNode,
} from 'react'
import { useTranslation } from 'react-i18next'
import { Logo } from './Logo'
import { TabBar } from './TabBar'
import { shellInfo, windowAction } from '../lib/shell'
import { isSessionsWindow } from '../lib/windows'
import { useAppStore } from '../store/app'

function WindowButton({
  label,
  danger,
  active,
  onClick,
  children,
}: {
  label: string
  danger?: boolean
  active?: boolean
  onClick: () => void
  children: ReactNode
}) {
  return (
    <button
      type="button"
      aria-label={label}
      title={label}
      onClick={onClick}
      className={
        'grid h-7 w-8 place-items-center rounded-md transition ' +
        (danger
          ? 'hover:bg-danger/15 hover:text-danger'
          : active
            ? 'bg-accent-soft text-accent'
            : 'text-muted hover:bg-panel hover:text-ink')
      }
    >
      {children}
    </button>
  )
}

/// Custom window chrome, rendered only inside moLink's native shells.
///
/// The square button is a fullscreen control (the whole app fills the display,
/// chrome included), not a window maximize: the session has its own immersive
/// fullscreen that shows the remote picture alone. Double-clicking the drag
/// area still maximizes the window.
export function TitleBar() {
  const { t } = useTranslation()
  const windowFullscreen = useAppStore((state) => state.windowFullscreen)
  const setWindowFullscreen = useAppStore((state) => state.setWindowFullscreen)
  const tabs = useAppStore((state) => state.tabs)
  const activeTabId = useAppStore((state) => state.activeTabId)
  const closeTab = useAppStore((state) => state.closeTab)
  const closeBehavior = useAppStore((state) => state.windowCloseBehavior)
  const rememberCloseChoice = useAppStore(
    (state) => state.rememberCloseChoice,
  )
  const askOnCloseMultiple = useAppStore((state) => state.askOnCloseMultiple)
  const syncClosePreferences = useAppStore(
    (state) => state.syncClosePreferences,
  )
  const sessions = isSessionsWindow()
  const [prompt, setPrompt] = useState(false)
  const [remember, setRemember] = useState(false)
  // null = centred by CSS; once dragged, explicit viewport coordinates.
  const [pos, setPos] = useState<{ x: number; y: number } | null>(null)
  const dragRef = useRef<{ dx: number; dy: number } | null>(null)
  // Press position of a title-bar drag that has not moved far enough yet:
  // starting the native move on press would swallow the second click of a
  // double-click (maximize/restore).
  const dragCandidate = useRef<{
    x: number
    y: number
    pointerId: number
  } | null>(null)

  // The main window and a secondary session window are separate processes.
  // Pick up a Settings change (for example re-enabling "ask when closing
  // multiple sessions") whenever this window gets focus or becomes visible.
  useEffect(() => {
    const sync = () => void syncClosePreferences()
    sync()
    const onVisibility = () => {
      if (!document.hidden) sync()
    }
    window.addEventListener('focus', sync)
    document.addEventListener('visibilitychange', onVisibility)
    return () => {
      window.removeEventListener('focus', sync)
      document.removeEventListener('visibilitychange', onVisibility)
    }
  }, [syncClosePreferences])

  if (!shellInfo.enabled || shellInfo.platform === 'macos') return null

  // Closing the window with two or more remote pictures open is ambiguous: the
  // user may mean "close all", "drop only the current one" or "keep them
  // running in the tray". A single session simply closes directly; the
  // Settings switch ("ask when closing multiple sessions") restores the prompt
  // after the user has checked "remember my choice".
  const closeSessionTab = () => {
    const id =
      activeTabId !== 'home'
        ? activeTabId
        : tabs.length > 0
          ? tabs[tabs.length - 1]!.id
          : ''
    if (id !== '') closeTab(id)
  }
  const closeAllTabs = () => {
    // Snapshot the ids: closeTab mutates the store while we iterate.
    for (const tab of [...tabs]) closeTab(tab.id)
  }
  const performClose = (choice: 'tray' | 'tab' | 'all') => {
    if (choice === 'tray') {
      windowAction('minimize')
      return
    }
    if (choice === 'tab') {
      closeSessionTab()
      return
    }
    closeAllTabs()
    windowAction('close')
  }
  const requestClose = () => {
    if (tabs.length === 0) {
      windowAction('close')
      return
    }
    if (tabs.length === 1) {
      // One session page never asks: follow a remembered tray choice, or
      // close the session together with the window.
      if (closeBehavior === 'tray') {
        windowAction('minimize')
        return
      }
      closeAllTabs()
      windowAction('close')
      return
    }
    if (!askOnCloseMultiple) {
      performClose(closeBehavior)
      return
    }
    setPos(null)
    setRemember(false)
    setPrompt(true)
  }
  const choose = (choice: 'tray' | 'tab' | 'all') => {
    if (remember) rememberCloseChoice(choice)
    setPrompt(false)
    setPos(null)
    setRemember(false)
    performClose(choice)
  }

  const interactiveTitleTarget = (target: EventTarget | null) =>
    target instanceof Element &&
    target.closest(
      'button, a, input, select, textarea, [role="button"], [data-no-drag], [draggable="true"]',
    ) !== null
  const onTitleBarPointerDown = (event: ReactPointerEvent<HTMLDivElement>) => {
    if (event.button !== 0) return
    if (interactiveTitleTarget(event.target)) return
    dragCandidate.current = {
      x: event.clientX,
      y: event.clientY,
      pointerId: event.pointerId,
    }
    try {
      event.currentTarget.setPointerCapture(event.pointerId)
    } catch {
      // Capture is a convenience; the drag still starts on a move inside.
    }
  }
  const onTitleBarPointerMove = (event: ReactPointerEvent<HTMLDivElement>) => {
    const start = dragCandidate.current
    if (start === null || start.pointerId !== event.pointerId) return
    if (
      Math.abs(event.clientX - start.x) < 4 &&
      Math.abs(event.clientY - start.y) < 4
    ) {
      return
    }
    dragCandidate.current = null
    try {
      event.currentTarget.releasePointerCapture(event.pointerId)
    } catch {
      // Already released by the browser.
    }
    windowAction('drag')
  }
  const endTitleBarPointer = (
    event: ReactPointerEvent<HTMLDivElement>,
  ) => {
    const start = dragCandidate.current
    dragCandidate.current = null
    if (start === null) return
    try {
      event.currentTarget.releasePointerCapture(start.pointerId)
    } catch {
      // Already released by the browser.
    }
  }
  const onTitleBarDoubleClick = (event: ReactMouseEvent<HTMLDivElement>) => {
    if (interactiveTitleTarget(event.target)) return
    windowAction('maximize')
  }

  const startDrag = (event: ReactPointerEvent<HTMLDivElement>) => {
    const card = event.currentTarget.parentElement
    if (card === null) return
    const rect = card.getBoundingClientRect()
    dragRef.current = {
      dx: event.clientX - rect.left,
      dy: event.clientY - rect.top,
    }
    setPos({ x: rect.left, y: rect.top })
    event.currentTarget.setPointerCapture(event.pointerId)
  }
  const onDrag = (event: ReactPointerEvent<HTMLDivElement>) => {
    const d = dragRef.current
    if (d === null) return
    setPos({
      x: Math.max(0, Math.min(window.innerWidth - 80, event.clientX - d.dx)),
      y: Math.max(0, Math.min(window.innerHeight - 40, event.clientY - d.dy)),
    })
  }
  const endDrag = (event: ReactPointerEvent<HTMLDivElement>) => {
    dragRef.current = null
    try {
      event.currentTarget.releasePointerCapture(event.pointerId)
    } catch {
      // The capture was already released (pointer cancelled).
    }
  }

  return (
    <>
      {prompt ? (
        <div className="fixed inset-0 z-50 bg-black/40">
          <div
            className="absolute w-[380px] max-w-[calc(100vw-24px)] rounded-xl border border-line-soft bg-surface p-4 shadow-xl"
            style={
              pos === null
                ? { left: '50%', top: '50%', transform: 'translate(-50%, -50%)' }
                : { left: pos.x, top: pos.y }
            }
          >
            <div
              className="cursor-move select-none text-[13px] font-medium text-ink"
              onPointerDown={startDrag}
              onPointerMove={onDrag}
              onPointerUp={endDrag}
              onPointerCancel={endDrag}
            >
              {t('window.closePromptTitle')}
            </div>
            <p className="mt-1 text-[11px] leading-relaxed text-muted">
              {t('window.closePromptBody', { count: tabs.length })}
            </p>
            <label className="mt-3 flex items-center gap-2 text-[11px] text-muted">
              <input
                type="checkbox"
                checked={remember}
                onChange={(event) => setRemember(event.target.checked)}
              />
              {t('window.rememberChoice')}
            </label>
            <div className="mt-4 flex flex-wrap justify-end gap-2">
              <button
                type="button"
                className="rounded-md px-3 py-1.5 text-[12px] text-muted hover:bg-panel"
                onClick={() => {
                  setPrompt(false)
                  setPos(null)
                  setRemember(false)
                }}
              >
                {t('window.cancel')}
              </button>
              <button
                type="button"
                className="rounded-md px-3 py-1.5 text-[12px] text-danger hover:bg-danger/10"
                onClick={() => choose('all')}
              >
                {t('window.closeAll')}
              </button>
              <button
                type="button"
                className="rounded-md px-3 py-1.5 text-[12px] text-muted hover:bg-panel"
                onClick={() => choose('tab')}
              >
                {t('window.closeTab')}
              </button>
              <button
                type="button"
                className="rounded-md bg-accent-soft px-3 py-1.5 text-[12px] text-accent"
                onClick={() => choose('tray')}
              >
                {t('window.minimizeToTray')}
              </button>
            </div>
          </div>
        </div>
      ) : null}
    <div
      className="relative z-20 flex h-10 shrink-0 select-none items-center border-b border-line-soft bg-surface/85 pl-3 pr-2 backdrop-blur"
      onPointerDown={onTitleBarPointerDown}
      onPointerMove={onTitleBarPointerMove}
      onPointerUp={endTitleBarPointer}
      onPointerCancel={endTitleBarPointer}
      onDoubleClick={onTitleBarDoubleClick}
    >
      <div className="flex items-center">
        <Logo size={17} />
      </div>

      {sessions ? (
        <>
          <div className="min-w-0 flex-1 overflow-hidden pl-1">
            <TabBar inline showHome={false} />
          </div>
          {/* A blank spacer to the right of the tabs: the tab strip stops
              before the window controls instead of running under them. The
              whole title bar is a drag area, so any blank spot works. */}
          <div className="h-full w-16 shrink-0" />
        </>
      ) : (
        <div className="h-full flex-1" />
      )}

      <div className="flex items-center gap-1">
        <WindowButton
          label={t('window.minimize')}
          onClick={() => windowAction('minimize')}
        >
          <Minus size={14} />
        </WindowButton>
        <WindowButton
          label={
            windowFullscreen
              ? t('window.exitFullscreen')
              : t('window.fullscreen')
          }
          active={windowFullscreen}
          onClick={() => setWindowFullscreen(!windowFullscreen)}
        >
          {windowFullscreen ? <Minimize2 size={13} /> : <Maximize2 size={13} />}
        </WindowButton>
        <WindowButton
          label={t('window.close')}
          danger
          onClick={requestClose}
        >
          <X size={15} />
        </WindowButton>
      </div>
    </div>
    </>
  )
}
