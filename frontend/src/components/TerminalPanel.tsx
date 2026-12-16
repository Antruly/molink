/// Remote terminal drawer.
///
/// Every tab rides the session connection: control messages keep the
/// `/ws/terminal` shapes (`term-open`, `term-attach`, `term-resize`,
/// `term-close`) and output arrives as `terminal_data` packets (0x1a), so no
/// second socket is opened and the host's per-viewer terminal budget is not
/// spent twice. Each tab has its own host-side id, byte counter (`seq`) and
/// xterm instance.
///
/// A session that closes reclaims the terminals it opened (protocol §4.1.4),
/// so a reconnect starts a fresh shell instead of attaching to a dead id. The
/// byte counter is still kept per tab: a replay frame may overlap what xterm
/// has already drawn, and the pure dedupe helper drops that overlap.
import { FitAddon } from '@xterm/addon-fit'
import { Terminal, type ITheme } from '@xterm/xterm'
import '@xterm/xterm/css/xterm.css'
import {
  ExternalLink,
  Plus,
  Terminal as TerminalIcon,
  X,
} from 'lucide-react'
import {
  useCallback,
  useEffect,
  useMemo,
  useRef,
  useState,
  type MutableRefObject,
} from 'react'
import { useTranslation } from 'react-i18next'
import type { SessionConnection } from '../lib/session-connection'
import { shellInfo } from '../lib/shell'
import {
  TERMINAL_DARK_THEME,
  TERMINAL_LIGHT_THEME,
  detectTerminalPlatform,
  resolveTerminalFont,
  systemFontFromSearch,
} from '../lib/terminal-font'
import {
  applyOutputFrame,
  createResizeDebouncer,
  terminalClose,
  terminalOpen,
  terminalResize,
  type ResizeDebouncer,
  type TerminalControl,
} from '../lib/terminal'
import { useAppStore } from '../store/app'

const MAX_TERMINALS = 4
const DEFAULT_COLS = 80
const DEFAULT_ROWS = 24
const encoder = new TextEncoder()

type ConnectionState =
  | 'connecting'
  | 'open'
  | 'closed'
  | 'fatal'
  | 'disabled'

type TabPhase = 'opening' | 'open' | 'exited' | 'lost'

interface TabState {
  key: number
  /// Label number, stable for the lifetime of the tab.
  n: number
  id: number | null
  phase: TabPhase
  exitCode: number | null
  cols: number
  rows: number
}

interface Size {
  cols: number
  rows: number
}

/// One xterm instance. It lives for as long as the tab id owns the same host
/// terminal; hiding the tab keeps its scrollback and cursor.
function TerminalTabView({
  terminalId,
  active,
  fontSize,
  initialFontSize,
  fontFamily,
  theme,
  onInput,
  onResize,
  registerWriter,
  registerTerminal,
}: {
  terminalId: number
  active: boolean
  fontSize: number
  initialFontSize: number
  fontFamily: string
  theme: ITheme
  onInput: (id: number, data: string) => void
  onResize: (id: number, cols: number, rows: number) => void
  registerWriter: (
    id: number,
    write: ((data: Uint8Array) => void) | null,
  ) => void
  /// Exposes the xterm instance so the tab shell's copy/paste/zoom actions
  /// can reach the active terminal.
  registerTerminal: (id: number, term: Terminal | null) => void
}) {
  const hostRef = useRef<HTMLDivElement | null>(null)
  const termRef = useRef<Terminal | null>(null)
  const fitRef = useRef<FitAddon | null>(null)
  const themeRef = useRef(theme)

  useEffect(() => {
    const host = hostRef.current
    if (host === null) return
    const term = new Terminal({
      cursorBlink: true,
      cursorStyle: 'block',
      fontSize: initialFontSize,
      fontFamily,
      lineHeight: 1.0,
      letterSpacing: 0,
      scrollback: 10000,
      allowProposedApi: true,
      convertEol: false,
      macOptionIsMeta: true,
      rightClickSelectsWord: true,
      theme: themeRef.current,
    })
    const fit = new FitAddon()
    term.loadAddon(fit)
    term.open(host)
    termRef.current = term
    fitRef.current = fit
    const dataSub = term.onData((data) => onInput(terminalId, data))
    term.attachCustomKeyEventHandler((event) => {
      if (event.type !== 'keydown') return true
      if (!(event.ctrlKey || event.metaKey) || !event.shiftKey) return true
      if (event.code === 'KeyC') {
        const selection = term.getSelection()
        if (selection !== '') {
          void navigator.clipboard?.writeText(selection).catch(() => undefined)
        }
        return false
      }
      if (event.code === 'KeyV') {
        void navigator.clipboard
          ?.readText()
          .then((text) => {
            if (text !== '') term.paste(text)
          })
          .catch(() => undefined)
        return false
      }
      return true
    })
    registerWriter(terminalId, (data) => term.write(data))
    registerTerminal(terminalId, term)

    const fitNow = () => {
      // A hidden tab has no measurable cell; fitting it would throw (or
      // produce a 1x1 grid), so wait for the tab to become active.
      if (host.clientWidth === 0 || host.clientHeight === 0) return
      try {
        fit.fit()
      } catch {
        return
      }
      onResize(terminalId, term.cols, term.rows)
    }
    let resizeTimer: number | undefined
    const scheduleFit = () => {
      window.clearTimeout(resizeTimer)
      resizeTimer = window.setTimeout(fitNow, 120)
    }
    const observer =
      typeof ResizeObserver === 'undefined'
        ? null
        : new ResizeObserver(scheduleFit)
    observer?.observe(host)
    fitNow()

    return () => {
      observer?.disconnect()
      window.clearTimeout(resizeTimer)
      dataSub.dispose()
      registerWriter(terminalId, null)
      registerTerminal(terminalId, null)
      term.dispose()
      termRef.current = null
      fitRef.current = null
    }
  }, [
    terminalId,
    initialFontSize,
    fontFamily,
    onInput,
    onResize,
    registerWriter,
    registerTerminal,
  ])

  // Follow the app skin without recreating the terminal: the scrollback and
  // cursor survive a light/dark switch.
  useEffect(() => {
    themeRef.current = theme
    const term = termRef.current
    if (term !== null) term.options.theme = theme
  }, [theme])

  // The toolbar's A-/A+ changes xterm's font size in place: the scrollback and
  // cursor stay, only the cell grid is refitted.
  useEffect(() => {
    const term = termRef.current
    const fit = fitRef.current
    const host = hostRef.current
    if (term === null || fit === null || host === null) return
    if (term.options.fontSize === fontSize) return
    term.options.fontSize = fontSize
    if (host.clientWidth === 0 || host.clientHeight === 0) return
    try {
      fit.fit()
      onResize(terminalId, term.cols, term.rows)
    } catch {
      // A hidden tab refits when it becomes active.
    }
  }, [fontSize, terminalId, onResize])

  useEffect(() => {
    if (!active) return
    const term = termRef.current
    const fit = fitRef.current
    const host = hostRef.current
    if (term === null || fit === null || host === null) return
    // The wrapper was `display: none` a moment ago; layout is available now,
    // but wait for the browser to actually paint the new size.
    const frame = requestAnimationFrame(() => {
      try {
        fit.fit()
      } catch {
        return
      }
      onResize(terminalId, term.cols, term.rows)
      term.focus()
    })
    return () => cancelAnimationFrame(frame)
  }, [active, terminalId, onResize])

  return (
    <div
      className="terminal-pane h-full w-full"
      style={{ backgroundColor: theme.background }}
    >
      <div ref={hostRef} className="terminal-host h-full w-full" />
    </div>
  )
}

/// Actions the tab shell's floating toolbar drives. The panel owns the xterm
/// instances and the socket; the toolbar only calls into them.
export interface TerminalPanelActions {
  copy: () => void
  paste: () => void
  zoomIn: () => void
  zoomOut: () => void
}

export function TerminalPanel({
  connection,
  live,
  onClose,
  onDisabled,
  fullPage = false,
  onPopOut,
  actionsRef,
}: {
  /// The session this drawer belongs to. The terminal has no socket of its
  /// own; it sends control messages and reads 0x1a bytes on this connection.
  connection: SessionConnection | null
  /// The owner session's phase is `live`. Reconnects are handled by the
  /// session itself, so this flips back to true on its own.
  live: boolean
  onClose: () => void
  /// The host has `terminal_enabled=false`. The session hides the toolbar
  /// entry so it cannot be clicked again.
  onDisabled?: () => void
  /// Standalone tab: fill the page instead of sliding in from the right.
  fullPage?: boolean
  /// Embedded drawer only: move this pane into its own tab.
  onPopOut?: () => void
  /// Publishes copy/paste/font actions for the floating toolbar.
  actionsRef?: MutableRefObject<TerminalPanelActions | null>
}) {
  const { t } = useTranslation()
  const [status, setStatus] = useState<ConnectionState>('connecting')
  const [tabs, setTabs] = useState<TabState[]>([])
  const [activeKey, setActiveKey] = useState(0)
  const [notice, setNotice] = useState<string | null>(null)
  const appTheme = useAppStore((state) => state.theme)
  const terminalTheme =
    appTheme === 'light' ? TERMINAL_LIGHT_THEME : TERMINAL_DARK_THEME
  const terminalFont = useMemo(
    () =>
      resolveTerminalFont(
        systemFontFromSearch(window.location.search),
        detectTerminalPlatform(
          shellInfo.platform,
          navigator.platform,
          navigator.userAgent,
        ),
      ),
    [],
  )
  const [fontSize, setFontSize] = useState(terminalFont.fontSize)
  const terminals = useRef(new Map<number, Terminal>())
  const registerTerminal = useCallback((id: number, term: Terminal | null) => {
    if (term === null) terminals.current.delete(id)
    else terminals.current.set(id, term)
  }, [])

  const connectionRef = useRef<SessionConnection | null>(connection)
  const tabsRef = useRef<TabState[]>([])
  const activeKeyRef = useRef(0)
  const nextKeyRef = useRef(1)
  const nextLabelRef = useRef(1)
  /// Tab key whose `term-open` is waiting for its `term-opened` reply.
  const pendingOpenRef = useRef<number | null>(null)
  /// Byte counters: id -> bytes rendered (the `seq` an attach must send).
  const seqRef = useRef(new Map<number, number>())
  /// Last fitted geometry per id, resent after a reconnect because the host
  /// keeps the old size while the socket was gone.
  const sizeRef = useRef(new Map<number, Size>())
  const writersRef = useRef(new Map<number, (data: Uint8Array) => void>())
  /// Output that arrived between `term-opened` and the tab's React commit.
  const queuedRef = useRef(new Map<number, Uint8Array[]>())
  const resizersRef = useRef(new Map<number, ResizeDebouncer>())
  /// Ids whose `term-attach` is in flight; an ambiguous `term_not_found`
  /// error belongs to the first one.
  const attachingRef = useRef<number[]>([])
  const disabledRef = useRef(false)
  const fatalRef = useRef(false)
  const tRef = useRef(t)
  const onDisabledRef = useRef(onDisabled)
  /// True once the panel has talked to a live session; until then `live=false`
  /// only means "still connecting", not "the connection dropped".
  const startedRef = useRef(false)

  useEffect(() => {
    tRef.current = t
    onDisabledRef.current = onDisabled
    connectionRef.current = connection
  })

  const commitTabs = useCallback((next: TabState[]) => {
    tabsRef.current = next
    setTabs(next)
  }, [])

  const selectTab = useCallback((key: number) => {
    activeKeyRef.current = key
    setActiveKey(key)
  }, [])

  const sendControl = useCallback((message: TerminalControl): boolean => {
    return connectionRef.current?.sendTerminalControl(message) ?? false
  }, [])

  const writeToTerminal = useCallback((id: number, data: Uint8Array) => {
    const write = writersRef.current.get(id)
    if (write !== undefined) {
      write(data)
      return
    }
    const queue = queuedRef.current.get(id)
    if (queue === undefined) {
      queuedRef.current.set(id, [data])
    } else {
      queue.push(data)
    }
  }, [])

  const registerWriter = useCallback(
    (id: number, write: ((data: Uint8Array) => void) | null) => {
      if (write === null) {
        writersRef.current.delete(id)
        return
      }
      writersRef.current.set(id, write)
      const queue = queuedRef.current.get(id)
      if (queue === undefined) return
      queuedRef.current.delete(id)
      for (const data of queue) write(data)
    },
    [],
  )

  const handleInput = useCallback((id: number, data: string) => {
    const tab = tabsRef.current.find((item) => item.id === id)
    if (tab === undefined || tab.phase !== 'open') return
    connectionRef.current?.sendTerminalInput(id, encoder.encode(data))
  }, [])

  const handleResize = useCallback(
    (id: number, cols: number, rows: number) => {
      sizeRef.current.set(id, { cols, rows })
      let resizer = resizersRef.current.get(id)
      if (resizer === undefined) {
        // TerminalTabView's ResizeObserver already debounces the fit by
        // 120 ms; this only coalesces same-tick reports before sending.
        resizer = createResizeDebouncer((nextCols, nextRows) => {
          sendControl(terminalResize(id, nextCols, nextRows))
        }, { delay: 0 })
        resizersRef.current.set(id, resizer)
      }
      resizer.update(cols, rows)
    },
    [sendControl],
  )

  const openTab = useCallback(() => {
    if (tabsRef.current.length >= MAX_TERMINALS) {
      setNotice(tRef.current('terminal.limit'))
      return
    }
    if (pendingOpenRef.current !== null) return
    if (connectionRef.current === null || !connectionRef.current.isLive()) {
      setNotice(tRef.current('terminal.unreachable'))
      return
    }
    const key = nextKeyRef.current++
    const n = nextLabelRef.current++
    const tab: TabState = {
      key,
      n,
      id: null,
      phase: 'opening',
      exitCode: null,
      cols: DEFAULT_COLS,
      rows: DEFAULT_ROWS,
    }
    pendingOpenRef.current = key
    setNotice(null)
    commitTabs([...tabsRef.current, tab])
    selectTab(key)
    sendControl(terminalOpen(tab.cols, tab.rows))
  }, [commitTabs, selectTab, sendControl])

  const closeTab = useCallback(
    (key: number) => {
      const tab = tabsRef.current.find((item) => item.key === key)
      if (tab === undefined) return
      if (
        tab.id !== null &&
        tab.phase !== 'exited' &&
        tab.phase !== 'lost'
      ) {
        sendControl(terminalClose(tab.id))
      }
      if (tab.id !== null) {
        seqRef.current.delete(tab.id)
        sizeRef.current.delete(tab.id)
        queuedRef.current.delete(tab.id)
        resizersRef.current.get(tab.id)?.cancel()
        resizersRef.current.delete(tab.id)
      }
      if (pendingOpenRef.current === key) pendingOpenRef.current = null
      const next = tabsRef.current.filter((item) => item.key !== key)
      commitTabs(next)
      if (activeKeyRef.current === key) {
        selectTab(next.length > 0 ? next[next.length - 1].key : 0)
      }
    },
    [commitTabs, selectTab, sendControl],
  )

  const handleExit = useCallback(
    (id: number, code: number) => {
      const tab = tabsRef.current.find((item) => item.id === id)
      // A tab closed while the exit was in flight has no xterm to write to.
      if (tab === undefined) return
      commitTabs(
        tabsRef.current.map((item) =>
          item.id === id
            ? { ...item, phase: 'exited', exitCode: code }
            : item,
        ),
      )
      const line = `\r\n${tRef.current('terminal.exit', { code })}\r\n`
      writeToTerminal(id, encoder.encode(line))
    },
    [commitTabs, writeToTerminal],
  )

  const handleControl = useCallback(
    (message: TerminalControl) => {
      switch (message.type) {
        case 'term-opened': {
          const key = pendingOpenRef.current
          if (key === null) {
            // The tab was closed while its open was in flight. The host has
            // already spawned it; close it instead of leaking a process.
            sendControl(terminalClose(message.id))
            return
          }
          pendingOpenRef.current = null
          seqRef.current.set(message.id, 0)
          setNotice(null)
          commitTabs(
            tabsRef.current.map((tab) =>
              tab.key === key
                ? { ...tab, id: message.id, phase: 'open' }
                : tab,
            ),
          )
          return
        }
        case 'term-attached': {
          // The attach is answered; stop treating a later id-less
          // term_not_found as this tab's.
          const index = attachingRef.current.indexOf(message.id)
          if (index >= 0) attachingRef.current.splice(index, 1)
          // The tab may have been closed while the attach was in flight; its
          // writer is gone and no notice belongs anywhere.
          if (
            message.truncated &&
            tabsRef.current.some((tab) => tab.id === message.id)
          ) {
            // The host's ring no longer held every byte this page asked for.
            // Say so on the terminal itself, before the replay frames arrive.
            const line = `\r\n${tRef.current('terminal.truncated')}\r\n`
            writeToTerminal(message.id, encoder.encode(line))
          }
          return
        }
        case 'term-exit':
          handleExit(message.id, message.code)
          return
        case 'error': {
          if (message.code === 'terminal_disabled') {
            fatalRef.current = true
            disabledRef.current = true
            setStatus('disabled')
            setNotice(tRef.current('terminal.disabled'))
            onDisabledRef.current?.()
            return
          }
          if (message.code === 'unauthorized') {
            fatalRef.current = true
            setStatus('fatal')
            setNotice(tRef.current('terminal.unauthorized'))
            return
          }
          // A newer host names the terminal in the error. Older hosts sent
          // no id; fall back to the order attaches were issued in.
          let errorId = message.id
          if (errorId !== undefined) {
            const index = attachingRef.current.indexOf(errorId)
            if (index >= 0) attachingRef.current.splice(index, 1)
          } else if (
            message.code === 'term_not_found' &&
            attachingRef.current.length > 0
          ) {
            errorId = attachingRef.current.shift()
          }
          if (message.code === 'term_not_found' && errorId !== undefined) {
            const lost = tabsRef.current.find((tab) => tab.id === errorId)
            if (lost !== undefined) {
              selectTab(lost.key)
              commitTabs(
                tabsRef.current.map((tab) =>
                  tab.id === errorId ? { ...tab, phase: 'lost' } : tab,
                ),
              )
              setNotice(tRef.current('terminal.lost'))
              return
            }
          }
          if (errorId !== undefined) {
            const tab = tabsRef.current.find((item) => item.id === errorId)
            if (tab !== undefined) selectTab(tab.key)
          }
          const detail = message.message ?? message.code
          if (message.code === 'term_limit' ||
              message.code === 'terminal_open_failed' ||
              message.code === 'terminal_unavailable') {
            const key = pendingOpenRef.current
            if (key !== null) {
              pendingOpenRef.current = null
              commitTabs(
                tabsRef.current.map((tab) =>
                  tab.key === key ? { ...tab, phase: 'lost' } : tab,
                ),
              )
            }
          }
          setNotice(tRef.current('terminal.error', { message: detail }))
          return
        }
        default:
          // Client-to-host messages never arrive from the host.
          return
      }
    },
    [commitTabs, handleExit, selectTab, sendControl, writeToTerminal],
  )

  // Terminal traffic on the session connection: control messages keep the
  // `/ws/terminal` shapes and 0x1a bytes carry output. The callbacks are stable
  // (all of their dependencies are stable `useCallback`s), so this subscribes
  // once per connection.
  useEffect(() => {
    if (connection === null) return
    return connection.addListener((event) => {
      if (event.kind === 'terminal-control') {
        handleControl(event.message)
        return
      }
      if (event.kind !== 'terminal-data') return
      const seq = seqRef.current.get(event.id)
      if (seq === undefined) return
      const applied = applyOutputFrame(seq, event)
      if (applied === null) return
      seqRef.current.set(event.id, applied.seq)
      writeToTerminal(event.id, applied.data)
    })
  }, [connection, handleControl, writeToTerminal])

  /// A session just became live: open the first terminal if the panel has
  /// none. A dropped session reclaims the terminals it opened (protocol
  /// §4.1.4), so there is nothing to re-attach.
  const resume = useCallback(() => {
    const conn = connectionRef.current
    if (conn === null) return
    if (!conn.terminalChannel()) {
      disabledRef.current = true
      setStatus('disabled')
      setNotice(tRef.current('terminal.disabled'))
      onDisabledRef.current?.()
      return
    }
    disabledRef.current = false
    fatalRef.current = false
    setStatus('open')
    if (tabsRef.current.length === 0) openTab()
  }, [openTab])

  useEffect(() => {
    if (!live) {
      // Still waiting for the first welcome: keep showing "connecting".
      if (!startedRef.current || fatalRef.current) return undefined
      setStatus('closed')
      // The host reclaims the terminals this connection opened when the
      // session ends, so their ids cannot be attached again. Drop the tabs:
      // a reconnect opens a fresh terminal.
      pendingOpenRef.current = null
      attachingRef.current = []
      seqRef.current.clear()
      sizeRef.current.clear()
      commitTabs([])
      return undefined
    }
    // Deferred one tick: the session flips to live during the owner tab's
    // commit, and StrictMode runs this effect twice before a timer fires.
    const timer = window.setTimeout(() => {
      startedRef.current = true
      resume()
    }, 0)
    return () => window.clearTimeout(timer)
  }, [commitTabs, live, resume])

  const reconnect = useCallback(() => {
    setNotice(null)
    const conn = connectionRef.current
    if (conn === null) return
    // The session owns reconnection; when it is still live the panel only has
    // to re-attach (for example after the host restarted the terminal).
    if (conn.isLive()) {
      resume()
      return
    }
    setStatus('connecting')
    conn.reconnectNow()
  }, [resume])

  /// The user closed the drawer: end every process they can see. Unmounting
  /// for another reason (switching the desktop tab unmounts the whole session
  /// view) only detaches, because the host deliberately keeps terminals alive
  /// when a viewer goes away.
  const closePanel = useCallback(() => {
    for (const tab of tabsRef.current) {
      if (
        tab.id !== null &&
        tab.phase !== 'exited' &&
        tab.phase !== 'lost'
      ) {
        sendControl(terminalClose(tab.id))
      }
    }
    onClose()
  }, [onClose, sendControl])

  useEffect(() => {
    // These maps live for the whole panel and are only mutated, so the
    // instances captured here are the ones the cleanup must drain.
    const resizers = resizersRef.current
    const writers = writersRef.current
    const queued = queuedRef.current
    const seqs = seqRef.current
    const sizes = sizeRef.current
    return () => {
      // Detach only; `closePanel` is what explicitly kills processes. A tab
      // switch or a lost browser connection keeps the host session running so
      // a reconnect can still attach to it. The session listener is removed by
      // its own effect.
      for (const resizer of resizers.values()) resizer.cancel()
      resizers.clear()
      writers.clear()
      queued.clear()
      seqs.clear()
      sizes.clear()
      attachingRef.current = []
    }
  }, [])

  const activeTab = tabs.find((tab) => tab.key === activeKey)

  const activeTerminal = useCallback((): Terminal | null => {
    const tab = tabs.find((item) => item.key === activeKey)
    if (!tab || tab.id === null) return null
    return terminals.current.get(tab.id) ?? null
  }, [activeKey, tabs])

  useEffect(() => {
    if (!actionsRef) return
    actionsRef.current = {
      copy: () => {
        const selection = activeTerminal()?.getSelection() ?? ''
        if (selection !== '') {
          void navigator.clipboard?.writeText(selection).catch(() => undefined)
        }
      },
      paste: () => {
        const terminal = activeTerminal()
        if (terminal === null || !navigator.clipboard?.readText) return
        void navigator.clipboard
          .readText()
          .then((text) => {
            if (text !== '') terminal.paste(text)
          })
          .catch(() => undefined)
      },
      zoomIn: () => setFontSize((size) => Math.min(22, size + 1)),
      zoomOut: () => setFontSize((size) => Math.max(9, size - 1)),
    }
    return () => {
      actionsRef.current = null
    }
  }, [actionsRef, activeTerminal])

  const connecting = status === 'connecting'
  const statusText =
    status === 'open'
      ? t('terminal.connected')
      : status === 'connecting'
        ? t('terminal.connecting')
        : status === 'disabled'
          ? t('terminal.disabledShort')
          : status === 'fatal'
            ? t('terminal.refused')
            : t('terminal.disconnected')

  return (
    <div
      data-local-input="true"
      className={
        fullPage
          ? 'relative flex h-full w-full min-h-0 flex-col bg-surface'
          : 'absolute inset-y-0 right-0 z-40 flex w-[min(96vw,900px)] flex-col border-l border-line bg-surface/95 shadow-2xl backdrop-blur-md'
      }
      onPointerDown={(event) => event.stopPropagation()}
      onPointerUp={(event) => event.stopPropagation()}
    >
      <div className="flex h-11 shrink-0 items-center gap-2 border-b border-line-soft px-3">
        <TerminalIcon size={15} className="text-accent" />
        <span className="text-[13px] font-medium">{t('terminal.title')}</span>
        <span
          className={
            'h-1.5 w-1.5 rounded-full ' +
            (status === 'open'
              ? 'bg-accent'
              : connecting
                ? 'animate-pulse bg-warn'
                : status === 'closed'
                  ? 'bg-muted/60'
                  : 'bg-danger')
          }
          aria-hidden="true"
        />
        <span className="text-[10px] text-muted">{statusText}</span>
        <div className="ml-auto flex items-center gap-0.5">
          {onPopOut ? (
            <button
              type="button"
              onClick={onPopOut}
              className="grid h-7 w-7 place-items-center rounded-md text-muted transition hover:bg-panel hover:text-ink"
              aria-label={t('session.openInTab')}
              title={t('session.openInTab')}
            >
              <ExternalLink size={14} />
            </button>
          ) : null}
          <button
            type="button"
            onClick={closePanel}
            className="grid h-7 w-7 place-items-center rounded-md text-muted transition hover:bg-panel hover:text-ink"
            aria-label={t('terminal.close')}
            title={t('terminal.close')}
          >
            <X size={15} />
          </button>
        </div>
      </div>

      <div className="flex h-9 shrink-0 items-center gap-1 overflow-x-auto border-b border-line-soft px-2">
        {tabs.map((tab) => (
          <div
            key={tab.key}
            className={
              'group flex shrink-0 items-center gap-1.5 rounded-lg pl-3 pr-1.5 text-[12px] transition ' +
              (tab.key === activeKey
                ? 'bg-accent-soft text-accent'
                : 'text-muted hover:bg-panel hover:text-ink')
            }
          >
            <button
              type="button"
              onClick={() => selectTab(tab.key)}
              className="flex items-center gap-1.5 py-1"
            >
              <span
                className={
                  'h-1.5 w-1.5 rounded-full ' +
                  (tab.phase === 'open'
                    ? 'bg-accent'
                    : tab.phase === 'opening'
                      ? 'animate-pulse bg-warn'
                      : tab.phase === 'exited'
                        ? 'bg-muted/60'
                        : 'bg-danger')
                }
                aria-hidden="true"
              />
              {t('terminal.tab', { n: tab.n })}
            </button>
            <button
              type="button"
              onClick={() => closeTab(tab.key)}
              className="grid h-5 w-5 place-items-center rounded text-muted transition hover:bg-panel hover:text-danger"
              aria-label={t('terminal.closeTab')}
              title={t('terminal.closeTab')}
            >
              <X size={12} />
            </button>
          </div>
        ))}
        {status !== 'disabled' ? (
          <button
            type="button"
            onClick={openTab}
            disabled={
              tabs.length >= MAX_TERMINALS ||
              tabs.some((tab) => tab.phase === 'opening')
            }
            className="ml-1 grid h-6 w-6 shrink-0 place-items-center rounded-md text-muted transition hover:bg-panel hover:text-ink disabled:cursor-not-allowed disabled:opacity-40"
            aria-label={t('terminal.new')}
            title={
              tabs.length >= MAX_TERMINALS
                ? t('terminal.limit')
                : t('terminal.new')
            }
          >
            <Plus size={14} />
          </button>
        ) : null}
      </div>

      {notice !== null ? (
        <div className="mx-2 mt-2 shrink-0 rounded-lg border border-danger/35 bg-danger/10 px-3 py-2 text-[11px] text-danger">
          {notice}
        </div>
      ) : null}

      {status === 'closed' ? (
        <div className="mx-2 mt-2 flex shrink-0 items-center gap-2 rounded-lg border border-warn/35 bg-warn/10 px-3 py-2 text-[11px] text-warn">
          <span className="min-w-0 flex-1">{t('terminal.disconnectedHint')}</span>
          <button
            type="button"
            onClick={reconnect}
            className="btn btn-primary h-7 shrink-0 px-2 text-[11px]"
          >
            {t('terminal.reconnect')}
          </button>
        </div>
      ) : null}

      <div
        className="relative min-h-0 flex-1 overflow-hidden"
        style={{ backgroundColor: terminalTheme.background }}
      >
        {status === 'disabled' ? (
          <div className="absolute inset-0 grid place-items-center px-6 text-center">
            <div className="max-w-sm text-[12px] text-muted">
              <TerminalIcon size={26} className="mx-auto mb-2 text-muted/70" />
              {t('terminal.disabled')}
            </div>
          </div>
        ) : null}
        {tabs.map((tab) =>
          tab.id === null ? null : (
            <div
              key={tab.key}
              className={
                tab.key === activeKey ? 'absolute inset-0' : 'hidden'
              }
            >
              <TerminalTabView
                terminalId={tab.id}
                active={tab.key === activeKey}
                fontSize={fontSize}
                initialFontSize={terminalFont.fontSize}
                fontFamily={terminalFont.fontFamily}
                theme={terminalTheme}
                onInput={handleInput}
                onResize={handleResize}
                registerWriter={registerWriter}
                registerTerminal={registerTerminal}
              />
            </div>
          ),
        )}
        {tabs.length === 0 && status !== 'disabled' ? (
          <div className="absolute inset-0 grid place-items-center px-6 text-center">
            <div className="text-[12px] text-muted">
              {connecting ? t('terminal.connecting') : t('terminal.empty')}
              {status === 'open' ? (
                <button
                  type="button"
                  onClick={openTab}
                  className="btn btn-primary mt-3 block h-8 px-3 text-[12px]"
                >
                  {t('terminal.new')}
                </button>
              ) : null}
            </div>
          </div>
        ) : null}
        {activeTab !== undefined &&
        activeTab.id === null &&
        activeTab.phase === 'opening' ? (
          <div className="pointer-events-none absolute inset-x-0 bottom-2 text-center text-[11px] text-muted">
            {t('terminal.opening')}
          </div>
        ) : null}
      </div>
    </div>
  )
}
