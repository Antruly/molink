import {
  Activity,
  ChevronDown,
  ClipboardCheck,
  ClipboardCopy,
  ClipboardPaste,
  ClipboardX,
  Command,
  ExternalLink,
  FolderOpen,
  Cpu,
  Crosshair,
  GripHorizontal,
  ShieldCheck,
  ShieldOff,
  Hand,
  Keyboard,
  LogOut,
  Maximize2,
  MessageSquare,
  Mic,
  MicOff,
  Minimize2,
  Monitor,
  Moon,
  MousePointer2,
  Pin,
  PinOff,
  Phone,
  PhoneOff,
  Radio,
  Settings2,
  Sun,
  Terminal as TerminalIcon,
  Volume2,
  VolumeX,
  Wrench,
  X,
} from 'lucide-react'
import { createPortal } from 'react-dom'
import {
  useCallback,
  useEffect,
  useMemo,
  useRef,
  useState,
  type ReactNode,
  type DragEvent as ReactDragEvent,
  type MouseEvent as ReactMouseEvent,
  type PointerEvent as ReactPointerEvent,
} from 'react'
import { useTranslation } from 'react-i18next'
import { MIN_FPS, fpsPlan, nextFpsUp } from '../lib/frame-rate'
import {
  createWheelAccumulator,
  LockStartGate,
  movePoint,
  PressedButtons,
  remoteButton,
  wheelNotches,
} from '../lib/pointer'
import { PointerInputQueue } from '../lib/pointer-batch'
import { RelativeInputQueue } from '../lib/pointer-rel'
import {
  locksChanged,
  readKeyboardLocks,
  type KeyboardLocks,
} from '../lib/key-locks'
import {
  ADVANCED_FPS_MAX,
  ADVANCED_FPS_MIN,
  advancedPresetMessage,
  codecExitsTruecolor,
  createAdvancedPresetPump,
  defaultAdvancedParams,
  presetMessage,
  presetPlan,
  viewerPresetAfterReply,
  type AdvancedQualityParams,
  type SessionPresetId,
} from '../lib/session-presets'
import {
  KEY_COMBOS,
  keySequence,
  shouldForwardKeys,
  type KeyCombo,
} from '../lib/key-combos'
import { keyToCode, normalizeKeyCode } from '../lib/key-code'
import { splitImeText } from '../lib/ime-text'
import { FADE_OPACITY_CLASS } from '../lib/proximity-fade'
import { hostCaptureStalled } from '../lib/capture-liveness'
import {
  statsAudioQuality,
  welcomeAudioBackend,
  welcomeAudioNote,
  welcomeAudioQuality,
} from '../lib/audio-stats'
import type { AudioQuality } from '../lib/audio-quality'
import { useProximityFade } from '../lib/use-proximity-fade'
import { Codec, codecName } from '../lib/protocol'
import { needsReconnect, type SessionToast } from '../lib/session-alerts'
import { collectDropEntries, stageRemoteDrop } from '../lib/file-drop'
import {
  comboForwardAnswer,
  shouldAskComboForward,
} from '../lib/combo-forward'
import {
  keyboardGrabApplicable,
  keyboardGrabAvailable,
  onKeyboardGrabReleased,
  setKeyboardGrab,
  setKeyboardGrabSurface,
  shellInfo,
  windowAction,
} from '../lib/shell'
import {
  localClipboardReadable,
  nativeClipboardBridge,
  readLocalClipboardRichText,
} from '../lib/shell-clipboard'
import { openSessionWindow } from '../lib/windows'
import { QualityPanel } from './QualityPanel'
import {
  sessionConnection,
  useAppStore,
  type SessionTab,
} from '../store/app'
import { RemoteCursor } from './RemoteCursor'
import { TileCanvas, type DisplayMode } from './TileCanvas'
import { PaneSlot } from './PaneSlot'
import { sessionToolEntries } from '../lib/session-tools'
import { clipboardReceiptNotice } from '../lib/clipboard-receipt'
import { VoiceCall } from '../lib/voice'

function formatBandwidth(bytesPerSecond: number): string {
  if (bytesPerSecond >= 1024 * 1024) {
    return `${(bytesPerSecond / (1024 * 1024)).toFixed(1)} MB/s`
  }
  if (bytesPerSecond >= 1024) {
    return `${Math.round(bytesPerSecond / 1024)} KB/s`
  }
  return `${bytesPerSecond} B/s`
}

/// Keys typed into local UI (chat, settings, forms) must stay local. Panels
/// that contain local controls mark themselves with `data-local-input` so a
/// focused button inside them is covered too.
function isLocalInputTarget(target: EventTarget | null): boolean {
  const element = target as HTMLElement | null
  if (element === null || typeof element.closest !== 'function') return false
  // The hidden IME input is part of the remote picture: it is focused so the
  // local IME can compose, but keys typed there still belong to the host.
  if (element.hasAttribute?.('data-remote-ime')) return false
  const tag = element.tagName
  if (
    tag === 'INPUT' ||
    tag === 'TEXTAREA' ||
    tag === 'SELECT' ||
    element.isContentEditable
  ) {
    return true
  }
  return element.closest('[data-local-input]') !== null
}

type OrientationLockApi = {
  lock?: (orientation: string) => Promise<void>
  unlock?: () => void
}

/// Mobile fullscreen should be landscape. The API is best-effort: it needs an
/// active fullscreen element and is missing on iOS Safari, where the request
/// simply stays a no-op.
function lockLandscapeOrientation(): void {
  try {
    const orientation = window.screen
      ?.orientation as unknown as OrientationLockApi | undefined
    if (orientation && typeof orientation.lock === 'function') {
      void orientation.lock('landscape').catch(() => undefined)
    }
  } catch {
    // Orientation locking is optional.
  }
}

function unlockScreenOrientation(): void {
  try {
    const orientation = window.screen
      ?.orientation as unknown as OrientationLockApi | undefined
    if (orientation && typeof orientation.unlock === 'function') {
      orientation.unlock()
    }
  } catch {
    // Ignore.
  }
}

function formatCallTime(seconds: number): string {
  const minutes = Math.floor(seconds / 60)
  return `${minutes}:${String(seconds % 60).padStart(2, '0')}`
}

function touchPrimary(): boolean {
  try {
    if (new URLSearchParams(window.location.search).get('touch') === '1') {
      return true
    }
    return window.matchMedia?.('(pointer: coarse)').matches ?? false
  } catch {
    return false
  }
}

/// The pinned-toolbar choice is a per-device UI preference. A blocked storage
/// API just means the toolbar starts unpinned.
function toolbarPinned(): boolean {
  try {
    return window.localStorage.getItem('molink.toolbarPinned') === '1'
  } catch {
    return false
  }
}


type ResolvedQuality =
  | 'turbo'
  | 'smooth'
  | 'balanced'
  | 'quality'
  | 'lossless'

/// Frame-rate window for a preset. Fixed tiers keep their plan's rate as both
/// the floor and the ceiling; only the load controller may lower it. "自动"
/// keeps the existing tier/load window.
function presetFpsPlan(presetId: SessionPresetId, tier: ResolvedQuality) {
  if (presetId === 'auto') return fpsPlan('auto', tier)
  const plan = presetPlan(presetId)
  return {
    min: plan.minFps,
    floor: plan.fps,
    max: plan.maxFps,
    start: plan.fps,
  }
}

/// Capture rate and pull interval per preset. The pull interval is the real
/// ceiling: the client asks for the next frame only after the previous one
/// arrived, so a shorter interval is what makes "smooth" actually smoother.
/// Two independent axes, labelled as two chips: how the bytes travel (direct,
/// hole-punched peer-to-peer, or through a relay) and which wire protocol
/// carries them (WebSocket, QUIC, UDP, TCP...). A relayed QUIC session is
/// RELAY + QUIC, not a single mixed value.
const PATH_LABELS: Record<string, string> = {
  direct: 'DIRECT',
  p2p: 'P2P',
  relay: 'RELAY',
  webrtc: 'WEBRTC',
}

const PROTOCOL_LABELS: Record<string, string> = {
  websocket: 'WS',
  http2: 'HTTP/2',
  http3: 'HTTP/3',
  quic: 'QUIC',
  udp: 'UDP',
  tcp: 'TCP',
}

/// One compact toolbar button that opens a menu of related actions. The
/// session toolbar is long; when it would scroll, the button groups collapse
/// into these menus instead of squeezing every button into one row.
interface ToolbarMenuItem {
  key: string
  label: string
  icon?: ReactNode
  onSelect: () => void
  disabled?: boolean
  active?: boolean
}

function ToolbarMenu({
  icon,
  label,
  title,
  items,
  disabled = false,
  footer,
}: {
  icon: ReactNode
  label: string
  title: string
  items: ToolbarMenuItem[]
  disabled?: boolean
  footer?: ReactNode
}) {
  const [open, setOpen] = useState(false)
  const [spot, setSpot] = useState<{ left: number; top: number } | null>(null)
  const button = useRef<HTMLButtonElement>(null)
  const holder = useRef<HTMLDivElement>(null)
  const surface = useRef<HTMLDivElement>(null)
  // Losing control disables the menu; the derived flag hides a stale popup
  // whose items would silently do nothing.
  const expanded = open && !disabled
  useEffect(() => {
    if (!expanded) return
    const close = (event: Event) => {
      const target = event.target as Node
      // The popup is portalled to the body, so it is not inside `holder`.
      if (holder.current?.contains(target)) return
      if (surface.current?.contains(target)) return
      setOpen(false)
    }
    document.addEventListener('pointerdown', close, true)
    const onScroll = () => setOpen(false)
    window.addEventListener('resize', onScroll)
    return () => {
      document.removeEventListener('pointerdown', close, true)
      window.removeEventListener('resize', onScroll)
    }
  }, [expanded])
  // The toolbar scrolls horizontally (`overflow-x: auto`), which clips any
  // absolutely positioned child. The menu is therefore portalled to the body
  // and placed from the button's viewport rect.
  const toggle = () => {
    if (disabled) return
    if (open) {
      setOpen(false)
      return
    }
    const rect = button.current?.getBoundingClientRect()
    if (!rect) return
    // Match the menu's maximum width so a long label or the footer note does
    // not run past the right edge of the window.
    const width = 256
    setSpot({
      left: Math.max(8, Math.min(rect.left, window.innerWidth - width - 8)),
      top: rect.bottom + 6,
    })
    setOpen(true)
  }
  return (
    <div ref={holder} className="shrink-0">
      <button
        ref={button}
        type="button"
        onClick={toggle}
        disabled={disabled}
        className={
          'btn btn-quiet flex h-7 shrink-0 items-center gap-0.5 !px-1.5' +
          (disabled ? ' opacity-40' : '')
        }
        title={title}
        aria-label={title}
        aria-haspopup="menu"
        aria-expanded={expanded}
      >
        {icon}
        <ChevronDown size={10} />
      </button>
      {expanded && spot
        ? createPortal(
            <div
              ref={surface}
              role="menu"
              aria-label={label}
              data-toolbar-menu="true"
              style={{ position: 'fixed', left: spot.left, top: spot.top }}
              className="z-[100] max-w-[16rem] min-w-44 rounded-md border border-line bg-surface p-1 text-[12px] text-ink shadow-lg"
            >
              {items.map((item) => (
                <button
                  key={item.key}
                  type="button"
                  role="menuitem"
                  disabled={item.disabled}
                  onClick={() => {
                    setOpen(false)
                    item.onSelect()
                  }}
                  className={
                    'flex w-full items-center gap-2 rounded px-2 py-1.5 text-left ' +
                    (item.active ? 'text-accent ' : '') +
                    (item.disabled ? 'opacity-40' : 'hover:bg-panel')
                  }
                >
                  {item.icon}
                  <span className="flex-1">{item.label}</span>
                </button>
              ))}
              {footer ? (
                <div className="mt-1 border-t border-line px-2 py-1.5 text-[10px] leading-snug text-muted">
                  {footer}
                </div>
              ) : null}
            </div>,
            document.body,
          )
        : null}
    </div>
  )
}

function formatOfferBytes(bytes: number): string {
  if (!Number.isFinite(bytes) || bytes <= 0) return '0 B'
  const units = ['B', 'KiB', 'MiB', 'GiB', 'TiB']
  let value = bytes
  let unit = 0
  while (value >= 1024 && unit < units.length - 1) {
    value /= 1024
    unit += 1
  }
  return `${unit === 0 || value >= 10 ? Math.round(value) : value.toFixed(1)} ${
    units[unit]
  }`
}

function SessionToastBanner({
  toast,
  label,
  onDismiss,
}: {
  toast: SessionToast | null | undefined
  label: (message: string) => string
  /// Receives the `at` stamp of the toast that was dismissed, so a queued fade
  /// cannot clear a newer message that arrived in the meantime.
  onDismiss: (at: number) => void
}) {
  // The parent keys this component by (id, at), so a refresh remounts it and
  // restarts the fade. Manual dismissal fades first, then clears the store.
  const [closing, setClosing] = useState(false)
  if (!toast) return null
  const dismiss = () => {
    if (closing) return
    setClosing(true)
    window.setTimeout(() => onDismiss(toast.at), 150)
  }
  const tone =
    toast.tone === 'error'
      ? 'border-danger/40 bg-danger/10 text-danger'
      : toast.tone === 'warn'
        ? 'border-warn/40 bg-warn/10 text-warn'
        : 'border-line bg-surface/95 text-ink'
  return (
    <div className="pointer-events-none absolute bottom-16 left-1/2 z-40 w-[min(92vw,32rem)] -translate-x-1/2">
      <div
        role="status"
        aria-live="polite"
        className={
          'pointer-events-auto flex items-start gap-2 rounded-xl border px-3 py-2 text-[12px] shadow-lg backdrop-blur transition-opacity duration-150 ' +
          tone +
          ' ' +
          (closing
            ? 'opacity-0'
            : 'opacity-100 animate-[molink-toast-lifetime_6000ms_ease-out_forwards]')
        }
      >
        <span className="min-w-0 flex-1 break-words">{label(toast.message)}</span>
        <button
          type="button"
          onClick={dismiss}
          className="shrink-0 rounded px-1 opacity-70 hover:opacity-100"
          aria-label={label('dismiss')}
          title={label('dismiss')}
        >
          <X size={13} />
        </button>
      </div>
    </div>
  )
}

export function SessionView({
  tab,
  popout = false,
}: {
  tab: SessionTab
  popout?: boolean
}) {
  const { t } = useTranslation()
  const localMode = useAppStore((state) => state.localMode)
  const qualityWatermark = useAppStore((state) => state.qualityWatermark)
  const watermarkFade = useAppStore((state) => state.watermarkFade)
  const autoAudio = useAppStore((state) => state.autoAudio)
  const setQualityWatermark = useAppStore((state) => state.setQualityWatermark)
  const setTabPreset = useAppStore((state) => state.setTabPreset)
  const setControlEnabled = useAppStore((state) => state.setControlEnabled)
  const closeTab = useAppStore((state) => state.closeTab)
  const createSession = useAppStore((state) => state.createSession)
  const setImmersive = useAppStore((state) => state.setImmersive)
  const setWindowFullscreen = useAppStore((state) => state.setWindowFullscreen)
  const setClipboardEnabled = useAppStore((state) => state.setClipboardEnabled)
  const pushToast = useAppStore((state) => state.pushToast)
  const setTabToast = useAppStore((state) => state.setTabToast)
  const immersive = useAppStore((state) => state.immersive)
  const theme = useAppStore((state) => state.theme)
  const toggleTheme = useAppStore((state) => state.toggleTheme)
  const setSettingsOpen = useAppStore((state) => state.setSettingsOpen)
  const settingsOpen = useAppStore((state) => state.settingsOpen)
  const advancedQuality = useAppStore((state) => state.advancedQuality)
  const setAdvancedQuality = useAppStore((state) => state.setAdvancedQuality)
  const setTabAdvanced = useAppStore((state) => state.setTabAdvanced)
  const qualityPanelOpen = useAppStore((state) => state.qualityPanelOpen)
  const setQualityPanelOpen = useAppStore(
    (state) => state.setQualityPanelOpen,
  )
  const keyboardGrab = useAppStore((state) => state.keyboardGrab)
  const localIme = useAppStore((state) => state.localIme)
  const comboForwardAsked = useAppStore((state) => state.comboForwardAsked)
  const comboForwardAnswered = useAppStore(
    (state) => state.comboForwardAnswered,
  )
  const setComboForwardAsked = useAppStore(
    (state) => state.setComboForwardAsked,
  )
  const markComboForwardAnswered = useAppStore(
    (state) => state.markComboForwardAnswered,
  )
  /// Persists the combo-forwarding switch. The shell command above only moves
  /// the actual X11 grab; this is the setting that survives a restart.
  const setKeyboardGrabSetting = useAppStore(
    (state) => state.setKeyboardGrab,
  )

  const welcome = tab.welcome
  const synthetic = welcome?.tiles.synthetic === true
  const inputAvailable = welcome?.input === true && !synthetic
  /// The host's input backend can inject relative motion (`welcome.
  /// input_relative`), which is what a locked pointer sends. Wayland portal
  /// has absolute positioning only and answers `false`, so the entry is not
  /// offered there instead of failing after the click.
  const relativeCapable = welcome?.input_relative === true
  // X11 keyboard grab: the remote picture owns the keyboard only while it is
  // focused and no local dialog is open. The shell additionally releases on
  // window blur, minimize, unmount and Ctrl+Alt+Shift+Escape.
  const grabEligible =
    keyboardGrab &&
    tab.phase === 'live' &&
    tab.controlEnabled &&
    inputAvailable &&
    !settingsOpen &&
    !qualityPanelOpen
  const [surfaceFocused, setSurfaceFocused] = useState(false)
  const grabWanted = grabEligible && surfaceFocused
  /// The surface element only exists once the first frame has arrived.
  const surfaceMounted = tab.frame !== null
  const clipboardAvailable = welcome?.clipboard === true

  const surfaceRef = useRef<HTMLDivElement>(null)
  /// Mirror of the shell's pointer-in-picture condition. Only used to stop
  /// forwarding in X11 grab mode; elsewhere it stays out of the decision.
  const pointerInSurface = useRef(false)
  const pressedKeys = useRef<Set<string>>(new Set())
  /// The CapsLock/NumLock state the host was last told about. Only changes
  /// travel: a keystroke with an unchanged state adds nothing to the wire.
  const keyboardLocks = useRef<KeyboardLocks | null>(null)
  const pressedButtons = useRef(new PressedButtons())
  /// Pointer moves are coalesced to one per animation frame. A drag can
  /// report hundreds of moves a second; sending each one put a burst of JSON
  /// ahead of the video frames and made the picture look frozen.
  const pointerQueue = useRef<PointerInputQueue | null>(null)
  /// Pointer-lock motion: the locked pointer only reports how far it wanted to
  /// go, so it takes the relative path (`k: "rel"`) instead of the position
  /// queue above. Summed per frame, never collapsed.
  const relQueue = useRef<RelativeInputQueue | null>(null)
  /// The first move after a lock carries the renderer's warp to the locked
  /// element's centre (see LockStartGate); it is dropped, not forwarded.
  const lockStart = useRef(new LockStartGate())
  const [surfaceSize, setSurfaceSize] = useState({ width: 0, height: 0 })
  /// First-use dialog for combo forwarding. `combo` is the toolbar sequence
  /// that opened it (null when the trigger was a physical Win key, which is
  /// forwarded normally and does not need replaying).
  const [comboPrompt, setComboPrompt] = useState<{
    combo: KeyCombo | null
    remember: boolean
  } | null>(null)
  // A rejected input event is transient: show the host's reason (the key code
  // it did not understand) through the same corner toast as other local
  // failures, so the session banner and its reconnect entry stay untouched.
  const [retryCode, setRetryCode] = useState('')
  const retryInputRef = useRef<HTMLInputElement>(null)
  const touchDevice = touchPrimary()
  /// The hidden input is the composition target for a desktop IME. Touch
  /// devices always keep it because their virtual keyboard types through
  /// `text` events; the setting only governs desktop composition.
  const textInputEnabled = touchDevice || localIme
  const [virtualMouse, setVirtualMouse] = useState(false)
  /// Pointer lock is a mode of its own: the local pointer is captured by the
  /// browser, the page sends motion only, and the remote cursor is drawn from
  /// the host's own `cursor-position` reports.
  const [pointerLocked, setPointerLocked] = useState(false)
  const [displayMode, setDisplayMode] = useState<DisplayMode>('fit')
  const [elementFullscreen, setElementFullscreen] = useState(
    () => document.fullscreenElement !== null,
  )
  const isFullscreen = elementFullscreen || immersive
  // The desktop drawer is one of the app-level panes, shown when this tab's
  // owner matches and it has not been promoted to its own tab. The pane is
  // mounted by PaneHost, so switching tabs or minimising does not rebuild it.
  const embeddedPane = useAppStore((state) =>
    state.panes.find(
      (pane) =>
        pane.ownerTabId === tab.id && pane.standaloneTabId === undefined,
    ),
  )
  const chatOpen = embeddedPane?.kind === 'chat'
  const filesOpen = embeddedPane?.kind === 'files'
  const terminalOpen = embeddedPane?.kind === 'terminal'
  const openPane = useAppStore((state) => state.openPane)
  // New messages while the chat drawer is closed still deserve a badge; the
  // chat pane reads the same connection when it is open.
  const [chatUnread, setChatUnread] = useState(0)
  const chatOpenRef = useRef(false)
  /// The host answered `terminal_disabled`; never show its toolbar entry again
  /// for this session. Until then the panel itself explains the refusal.
  /// The pane itself explains a host that refuses the terminal; keeping the
  /// entry visible lets it do so (an unset capability must not hide it).
  const terminalDisabled = false
  /// The terminal endpoint authenticates with the host session token, so wait
  /// for the live welcome. A host that answered `terminal_disabled` never
  /// shows the entry again in this session.
  /// The chat/files/terminal entries are built once and rendered by both the
  /// wide toolbar and the compact tools menu, so the two paths can never
  /// disagree about whether the terminal is available.
  const sessionEntries = sessionToolEntries({
    phase: tab.phase,
    terminalDisabled,
    chatLabel: t('session.chat'),
    filesLabel: t('session.files'),
    terminalLabel: t('terminal.title'),
  })
  /// A drop with no file panel open cannot name a remote folder.
  const remoteDir = ''
  const [dropActive, setDropActive] = useState(false)
  const dropDepth = useRef(0)
  // The player lives in the connection, so a background tab keeps playing and
  // the toggle reflects that when the tab is shown again.
  const [audioOn, setAudioOn] = useState(
    () => sessionConnection(tab.id)?.audioActive() ?? false,
  )
  const [audioVolume, setAudioVolume] = useState(
    () => sessionConnection(tab.id)?.getAudioVolume() ?? 0.8,
  )
  const audioAvailable = welcome?.audio === true && welcome.audio_format != null
  // A host that was built without a working loopback backend used to hide the
  // audio control silently. The welcome now names the reason, so the toolbar
  // can show a disabled speaker with that reason in its tooltip.
  const audioUnavailableNote = welcomeAudioNote(welcome)
  // Which backend records the loopback; the stats card already names it in the
  // same words, so the toolbar tooltip uses the same translation.
  const audioBackend = welcomeAudioBackend(welcome)
  const audioBackendHint =
    audioBackend === ''
      ? ''
      : t('session.audioBackendHint', { backend: audioBackend })
  // The host's audio quality profile: the welcome names it at connect; a live
  // switch arrives as an audio resume marker and is remembered against the
  // profile the welcome announced, so a reconnect re-anchors on the new welcome.
  const welcomeQuality = welcomeAudioQuality(welcome)
  const [audioQualityLive, setAudioQualityLive] = useState<{
    base: AudioQuality | ''
    quality: AudioQuality
  } | null>(null)
  const audioQuality =
    audioQualityLive !== null && audioQualityLive.base === welcomeQuality
      ? audioQualityLive.quality
      : welcomeQuality
  const audioQualityLabel =
    audioQuality === 'high'
      ? t('stats.audioQualityHigh')
      : audioQuality === 'balanced'
        ? t('stats.audioQualityBalanced')
        : audioQuality === 'low'
          ? t('stats.audioQualityLow')
          : ''
  const audioQualityHint =
    audioQualityLabel === ''
      ? ''
      : t('session.audioQualityHint', { quality: audioQualityLabel })
  const audioToggleLabel =
    (audioOn ? t('session.audioOff') : t('session.audioOn')) +
    (audioBackendHint === '' ? '' : ` · ${audioBackendHint}`) +
    (audioQualityHint === '' ? '' : ` · ${audioQualityHint}`)
  // A manual mute sticks for this connection; the preference only decides
  // what happens when a session comes up.
  const audioMutedRef = useRef(false)
  const audioVolumeRef = useRef(audioVolume)
  const autoAvailableRef = useRef(audioAvailable)
  useEffect(() => {
    audioVolumeRef.current = audioVolume
  }, [audioVolume])
  useEffect(() => {
    autoAvailableRef.current = audioAvailable
  }, [audioAvailable])
  const [callPhase, setCallPhase] = useState<'idle' | 'ringing' | 'active'>(
    'idle',
  )
  const [callStartedAt, setCallStartedAt] = useState<number | null>(null)
  const [callMuted, setCallMuted] = useState(false)
  const [callNotice, setCallNotice] = useState<string | null>(null)
  const [hostMic, setHostMic] = useState(true)
  const [callSeconds, setCallSeconds] = useState(0)
  const voiceRef = useRef<VoiceCall | null>(null)
  const callAvailable = welcome?.call === true
  // The call bar floats over the remote picture; let the user drag it out of
  // the way (it used to sit on top of the friendly toolbar with no handle).
  const callBarRef = useRef<HTMLDivElement>(null)
  const callDrag = useRef<{
    offsetX: number
    offsetY: number
    startX: number
    startY: number
    moved: boolean
  } | null>(null)
  const [callPos, setCallPos] = useState<{ x: number; y: number } | null>(null)
  const [quickOpen, setQuickOpen] = useState(toolbarPinned)
  const [quickPos, setQuickPos] = useState<{ x: number; y: number } | null>(null)
  const quickBarRef = useRef<HTMLDivElement>(null)
  /// The toolbar would scroll at this width: collapse the button groups into
  /// menus instead of hiding actions behind a horizontal scroll.
  const [compactBar, setCompactBar] = useState(false)
  /// Pinned toolbar: stays open instead of collapsing back into the floating
  /// ball. The choice is a per-device UI preference, kept in localStorage.
  const [barPinned, setBarPinned] = useState(toolbarPinned)
  /// Width the expanded toolbar needs, measured while it still fits.
  const expandedBarWidth = useRef(0)
  const quickDrag = useRef<{
    offsetX: number
    offsetY: number
    startX: number
    startY: number
    moved: boolean
  } | null>(null)
  const quickSuppressClick = useRef(false)
  const [mobilePos, setMobilePos] = useState<{ x: number; y: number } | null>(
    null,
  )
  // The touch toolbar lives behind an edge badge instead of covering the
  // remote picture all the time.
  const [mobileToolsOpen, setMobileToolsOpen] = useState(false)
  const mobileDockRef = useRef<HTMLDivElement>(null)
  const mobileDrag = useRef<{
    offsetX: number
    offsetY: number
    startX: number
    startY: number
  } | null>(null)
  const [autoTier, setAutoTier] = useState<ResolvedQuality>('balanced')
  const sessionRootRef = useRef<HTMLDivElement>(null)
  // The three overlays that step out of the way when the pointer comes close.
  // Each keeps its own rectangle and verdict: reaching for the corner badges
  // must not hide the stats bar at the opposite corner.
  const watermarkBadgesRef = useRef<HTMLDivElement>(null)
  const watermarkStatsRef = useRef<HTMLDivElement>(null)
  const watermarkConnectingRef = useRef<HTMLDivElement>(null)
  const watermarkProximity = useProximityFade(
    {
      badges: watermarkBadgesRef,
      stats: watermarkStatsRef,
      connecting: watermarkConnectingRef,
    },
    { enabled: watermarkFade },
  )
  const panPointer = useRef<{ x: number; y: number } | null>(null)
  const statsRef = useRef(tab.stats)
  const hostRef = useRef({ fps: 0, buildMs: 0 })
  const autoModeRef = useRef<SessionPresetId>('smooth')
  const autoRef = useRef<{
    tier: ResolvedQuality | null
    streak: number
    lastChange: number
  }>({ tier: null, streak: 0, lastChange: 0 })
  const keyboardRef = useRef<HTMLTextAreaElement>(null)
  const virtualPos = useRef({ x: 0.5, y: 0.5 })
  const touchPoints = useRef(new Map<number, { x: number; y: number }>())
  const touchStart = useRef<{
    time: number
    x: number
    y: number
    moved: boolean
  } | null>(null)
  const longPressTimer = useRef<number | null>(null)
  const suppressTap = useRef(false)
  const scrollAccum = useRef({ x: 0, y: 0 })
  // Wheel notches the host has not received yet: a trackpad's 3 px steps add
  // up here instead of each becoming a whole notch.
  const wheelAccum = useRef(createWheelAccumulator())
  const lastCentroid = useRef<{ x: number; y: number } | null>(null)
  const composingRef = useRef(false)

  // The viewer owns the preset. A host reply only updates the "actual" line;
  // it never moves this selector (that was the "被改回去" bug).
  const presetId: SessionPresetId = viewerPresetAfterReply(
    tab.preset ?? 'smooth',
    tab.appliedPreset,
  )
  const preset = presetPlan(presetId)
  const resolvedMode: ResolvedQuality =
    presetId === 'auto' ? autoTier : preset.mode
  // Stream codecs the toolbar may offer: the host can encode them and this
  // page can decode them. Empty for hosts that do not advertise the list.
  const codecOptions = tab.codecOptions ?? []
  // Codecs this viewer offered that the host has no encoder for. Named in the
  // quality panel so the shorter encoder list reads as a host downgrade.
  const codecsRefused = tab.codecsRefused ?? []
  const codecPreference = tab.codecPreference ?? 'auto'
  // The advanced panel's per-device values. Memoised so the 300 ms debounce
  // effect does not restart on unrelated renders.
  const advancedParams = useMemo<AdvancedQualityParams>(
    () => tab.advanced ?? defaultAdvancedParams(presetId),
    [tab.advanced, presetId],
  )
  // Advanced mode's rate is derived, not mirrored into state: the panel owns
  // it, so there is no second copy that can drift (and no setState during an
  // effect just to copy a prop).
  const advancedFps = Math.max(
    ADVANCED_FPS_MIN,
    Math.min(ADVANCED_FPS_MAX, Math.round(advancedParams.fps)),
  )
  // An explicit encoder the host cannot run (or this page cannot decode)
  // keeps the picture on tiles. Say which one instead of silently leaving the
  // stream off.
  const codecUnavailable =
    codecPreference !== 'auto' && codecPreference !== 'tiles' &&
    (tab.codecAvailable === false ||
      (codecOptions.length > 0 && !codecOptions.includes(codecPreference)))
  // Average frame rate: the preset's own rate (or the tier window in auto),
  // then lowered by the load controller while the host or link is saturated.
  // The host never raises it back.
  const [targetFps, setTargetFps] = useState(() =>
    presetFpsPlan(presetId, resolvedMode).start,
  )
  const targetFpsRef = useRef(targetFps)
  const presetRef = useRef(presetId)
  const resolvedModeRef = useRef(resolvedMode)
  const planRef = useRef(presetFpsPlan(presetId, resolvedMode))
  const fpsState = useRef({
    target: targetFps,
    good: 0,
    bad: 0,
    lastChange: 0,
  })
  const effectiveTargetFps = advancedQuality ? advancedFps : targetFps
  const pullMs = Math.max(
    16,
    Math.round(1000 / Math.max(1, effectiveTargetFps)),
  )

  const connection = useCallback(
    () => sessionConnection(tab.id),
    [tab.id],
  )
  // A live switch reaches the page as an audio resume marker, which carries
  // the new profile name.
  useEffect(() => {
    const conn = connection()
    if (!conn) return
    return conn.addListener((event) => {
      if (event.kind !== 'audio-resume' || event.quality === undefined) return
      const next = statsAudioQuality(event.quality)
      if (next !== '') {
        setAudioQualityLive({ base: welcomeQuality, quality: next })
      }
    })
  }, [connection, tab.phase, welcomeQuality])
  /// The queue outlives reconnects (same tab id); its send callback resolves
  /// the live connection every time so a reconnect needs no new queue.
  const pointerInput = useCallback(() => {
    if (pointerQueue.current === null || pointerQueue.current.isClosed) {
      pointerQueue.current = new PointerInputQueue(
        (events) => connection()?.sendInputEvents(events),
        {
          request: (callback) => window.requestAnimationFrame(callback),
          cancel: (handle) => window.cancelAnimationFrame(handle),
        },
      )
    }
    return pointerQueue.current
  }, [connection])
  const relativeInput = useCallback(() => {
    if (relQueue.current === null || relQueue.current.isClosed) {
      relQueue.current = new RelativeInputQueue(
        (events) => connection()?.sendInputEvents(events),
        {
          request: (callback) => window.requestAnimationFrame(callback),
          cancel: (handle) => window.cancelAnimationFrame(handle),
        },
      )
    }
    return relQueue.current
  }, [connection])

  const clipboardOffer = tab.clipboardOffer ?? null
  const clipboardOfferPercent =
    clipboardOffer !== null && clipboardOffer.bytes > 0
      ? Math.min(
          100,
          Math.round(
            (clipboardOffer.received / clipboardOffer.bytes) * 100,
          ),
        )
      : 0

  useEffect(() => {
    if (tab.phase !== 'live') {
      audioMutedRef.current = false
      return
    }
    if (!autoAudio || !autoAvailableRef.current) return
    if (audioMutedRef.current || audioOn) return
    const conn = connection()
    if (!conn) return
    const start = () => {
      conn.setAudioVolume(audioVolumeRef.current)
      conn.startAudio()
      setAudioOn(conn.audioActive())
    }
    start()
    if (conn.audioActive()) return
    // The browser's autoplay policy can refuse an AudioContext that was not
    // created inside a gesture. The connect click happened a while ago, so
    // retry on the first interaction the user makes with the page instead of
    // making them find the speaker button.
    const kick = () => {
      if (audioMutedRef.current) return
      start()
    }
    window.addEventListener('pointerdown', kick, { once: true })
    window.addEventListener('keydown', kick, { once: true })
    return () => {
      window.removeEventListener('pointerdown', kick)
      window.removeEventListener('keydown', kick)
    }
    // eslint-disable-next-line react-hooks/exhaustive-deps
  }, [tab.phase, autoAudio, audioOn, connection])

  // The host has 60 s to approve an access request; show the remaining time
  // and let the requester cancel instead of waiting forever.
  const [approvalNow, setApprovalNow] = useState(0)
  const approvalLeft =
    tab.notice === 'waiting_approval' && tab.approvalDeadline && approvalNow > 0
      ? Math.max(0, Math.ceil((tab.approvalDeadline - approvalNow) / 1000))
      : null
  useEffect(() => {
    if (tab.notice !== 'waiting_approval') return
    const tick = () => setApprovalNow(Date.now())
    const immediate = window.setTimeout(tick, 0)
    const timer = window.setInterval(tick, 500)
    return () => {
      window.clearTimeout(immediate)
      window.clearInterval(timer)
    }
  }, [tab.notice])
  // A connection that has not come up after three seconds offers a cancel:
  // the user is otherwise stuck on a tab that may never connect.
  // A connection that has not come up after three seconds offers a cancel.
  // The clock only ticks while connecting, so nothing re-renders otherwise.
  const [clock, setClock] = useState(() => Date.now())
  useEffect(() => {
    if (tab.phase !== 'connecting') return
    const timer = window.setInterval(() => setClock(Date.now()), 500)
    return () => window.clearInterval(timer)
  }, [tab.phase])
  const showCancel =
    tab.phase === 'connecting' &&
    tab.connectStartedAt !== undefined &&
    clock - tab.connectStartedAt >= 3000
  const abandonConnect = useCallback(() => {
    closeTab(tab.id)
  }, [closeTab, tab.id])

  const cancelApproval = useCallback(() => {
    connection()?.disconnect()
    closeTab(tab.id)
  }, [connection, closeTab, tab.id])
  useEffect(() => {
    if (tab.notice !== 'waiting_approval' || approvalLeft !== 0) return
    cancelApproval()
  }, [approvalLeft, cancelApproval, tab.notice])
  // Countdown to the next automatic reconnect while the session is down.
  const [retryNow, setRetryNow] = useState(0)
  const retryLeft =
    tab.phase === 'disconnected' && tab.retryAt && retryNow > 0
      ? Math.max(0, Math.ceil((tab.retryAt - retryNow) / 1000))
      : null
  useEffect(() => {
    if (tab.phase !== 'disconnected') return
    const tick = () => setRetryNow(Date.now())
    const immediate = window.setTimeout(tick, 0)
    const timer = window.setInterval(tick, 500)
    return () => {
      window.clearTimeout(immediate)
      window.clearInterval(timer)
    }
  }, [tab.phase, tab.retryAt])

  const requestAccessFromError = useCallback(() => {
    createSession(
      tab.host,
      tab.port,
      '',
      tab.label,
      false,
      true,
      tab.mode,
      tab.intent,
      tab.deviceId,
      undefined,
      undefined,
      tab.forceRelay,
    )
    closeTab(tab.id)
  }, [closeTab, createSession, tab.host, tab.label, tab.port, tab.id, tab.mode, tab.intent, tab.deviceId, tab.forceRelay])
  const reconnect = useCallback(() => {
    connection()?.connect(
      tab.host,
      tab.port,
      tab.token,
      tab.token === '',
      tab.deviceId,
      tab.forceRelay,
    )
  }, [connection, tab.host, tab.port, tab.token, tab.deviceId, tab.forceRelay])
  // A wrong verification code is a policy answer, not a network failure.
  // Ask for a new code instead of reconnecting with the same one. Both codes
  // mean "the credential is not usable": `unauthorized` from the session
  // hello, `invalid_token` from the login API.
  // `host_locked` is the same answer as a rejected code from the user's point
  // of view: the host wants the code again, and the code is what unlocks it.
  const needsCode =
    tab.errorCode === 'unauthorized' || tab.errorCode === 'invalid_token' ||
    tab.errorCode === 'host_locked'
  // Rate limiting has a different remedy (wait / stop), so it must not look
  // like a mistyped code.
  const rateLimited =
    tab.errorCode === 'too_many_attempts' || tab.errorCode === 'ip_banned'
  // A rejected display-mode change is not a broken link: reconnecting cannot
  // fix it, and the backend cannot apply the mode at all.
  const displayModeError =
    tab.errorCode === 'display_mode_failed' ||
    tab.errorCode === 'display_mode_unsupported' ||
    tab.errorCode === 'display_mode_busy'
  // Only a link/credential/handshake failure is fixed by reconnecting. A
  // rejected input, a preset or a decoder error keeps the session usable; its
  // banner gets a dismiss button instead of a reconnect prompt.
  const reconnectAvailable =
    tab.error !== null && needsReconnect(tab.errorCode ?? null, tab.error)
  const submitCode = () => {
    const value = retryCode.trim()
    if (value === '') return
    setRetryCode('')
    connection()?.connect(
      tab.host,
      tab.port,
      value,
      false,
      tab.deviceId,
      tab.forceRelay,
    )
  }

  // Once the host reports the credential was used or replaced, put the cursor
  // straight back in the code field. The device address stays in the tab, so
  // only the six digits need typing.
  useEffect(() => {
    if (!needsCode) return
    const input = retryInputRef.current
    if (input === null) return
    input.focus()
    input.select()
  }, [needsCode, tab.errorCode])

  // A background tab is throttled and may miss frames; resync as soon as it
  // becomes visible again instead of waiting for the next pull.
  useEffect(() => {
    const onVisible = () => {
      if (document.visibilityState !== 'visible') return
      if (tab.phase !== 'live') return
      // The per-session back buffer is kept current by the background pull, so
      // the returning view only needs the newest frame, not a keyframe.
      connection()?.requestFrame()
    }
    document.addEventListener('visibilitychange', onVisible)
    return () => document.removeEventListener('visibilitychange', onVisible)
  }, [connection, tab.phase])

  useEffect(() => {
    const points = touchPoints.current
    return () => {
      if (longPressTimer.current !== null) {
        window.clearTimeout(longPressTimer.current)
        longPressTimer.current = null
      }
      points.clear()
      touchStart.current = null
      suppressTap.current = false
    }
  }, [tab.id])

  useEffect(() => {
    if (tab.phase !== 'live') return
    const timer = window.setInterval(() => {
      if (document.visibilityState === 'hidden') return
      connection()?.requestFrame()
    }, pullMs)
    // WebKitGTK marks a window hidden when it loses focus. Keep a slow pull so
    // the session still receives its first frame and stays current instead of
    // freezing until the user clicks the window.
    const hiddenTimer = window.setInterval(() => {
      if (document.visibilityState !== 'hidden') return
      connection()?.requestFrame()
    }, 1000)
    return () => {
      window.clearInterval(timer)
      window.clearInterval(hiddenTimer)
    }
  }, [tab.phase, tab.id, connection, pullMs])

  useEffect(() => {
    const update = () => {
      const active = document.fullscreenElement !== null
      setElementFullscreen(active)
      // In a browser the Fullscreen API is the only fullscreen surface; Esc
      // must also bring the app chrome back.
      if (!active && !shellInfo.enabled) setImmersive(false)
    }
    document.addEventListener('fullscreenchange', update)
    return () => document.removeEventListener('fullscreenchange', update)
  }, [setImmersive])

  useEffect(() => {
    chatOpenRef.current = chatOpen
  }, [chatOpen])

  function stopVoiceCall() {
    voiceRef.current?.stop()
    voiceRef.current = null
    setCallPhase('idle')
    setCallStartedAt(null)
    setCallMuted(false)
    setCallSeconds(0)
  }

  function handleCallEvent(event: {
    action: string
    hostMicrophone?: boolean
    startedMs?: number
    message?: string
  }) {
    if (event.action === 'ringing') {
      setCallPhase('ringing')
      setCallNotice(null)
    } else if (event.action === 'accepted') {
      setCallPhase('active')
      setCallStartedAt(event.startedMs ?? Date.now())
      setCallSeconds(0)
      setCallNotice(null)
      setHostMic(event.hostMicrophone !== false)
      const voice = new VoiceCall()
      voiceRef.current = voice
      const activeConnection = connection()
      void voice
        .start((pcm) => activeConnection?.sendVoice(pcm))
        .then((result) => {
          if (result.mic) return
          setCallNotice(
            result.reason === 'unsupported'
              ? 'mic_insecure'
              : result.reason === 'denied'
                ? 'mic_denied'
                : result.reason === 'missing'
                  ? 'mic_missing'
                  : result.reason === 'busy'
                    ? 'mic_busy'
                    : 'no_mic',
          )
        })
    } else if (event.action === 'declined') {
      stopVoiceCall()
      setCallNotice('declined')
    } else if (event.action === 'ended') {
      stopVoiceCall()
    } else if (event.action === 'audio_error') {
      setCallNotice('audio_error')
    }
  }

  const hangupVoiceCall = () => {
    connection()?.hangupCall()
    stopVoiceCall()
  }

  /// Starting a call lives in the desktop toolbar now that chat is its own
  /// pane: the call belongs to this picture session, not to the chat drawer.
  const startVoiceCall = () => {
    connection()?.inviteCall()
    setCallPhase('ringing')
    setCallNotice(null)
  }

  const toggleCallMute = () => {
    const next = !callMuted
    setCallMuted(next)
    voiceRef.current?.setMuted(next)
  }

  // A mounted view is the foreground session: full-rate pull, and the only
  // one allowed to write the local text clipboard from the remote.
  useEffect(() => {
    const active = connection()
    if (!active) return
    active.setForeground(true)
    return () => active.setForeground(false)
  }, [connection])

  useEffect(() => {
    const active = connection()
    if (!active) return
    // Chat has its own listener inside the app-level chat pane; this one only
    // carries the desktop badge, voice call and input notices.
    return active.addListener((event) => {
      if (event.kind === 'chat') {
        if (!chatOpenRef.current) setChatUnread((count) => count + 1)
      } else if (event.kind === 'voice') {
        voiceRef.current?.pushRemote(event.data)
      } else if (event.kind === 'call') {
        handleCallEvent(event)
      } else if (event.kind === 'notice') {
        pushToast(
          tab.id,
          String(t('session.inputRejected', { message: event.message })),
          'warn',
        )
      } else if (event.kind === 'clipboard-applied') {
        // The host applied this copy. Only a fragment it had to drop is worth
        // a toast: the text pasted fine, so a notice on every Ctrl+C would be
        // noise, but lost formatting is what makes a copy look broken.
        const notice = clipboardReceiptNotice(event)
        if (notice !== '') {
          pushToast(tab.id, String(t(`session.${notice}`)), 'warn')
        }
      }
    })
  }, [connection, pushToast, tab.id, t])

  useEffect(() => {
    if (callPhase !== 'active' || callStartedAt === null) return
    const timer = window.setInterval(() => {
      setCallSeconds(Math.floor((Date.now() - callStartedAt) / 1000))
    }, 1000)
    return () => window.clearInterval(timer)
  }, [callPhase, callStartedAt])

  useEffect(() => {
    return () => {
      voiceRef.current?.stop()
      voiceRef.current = null
      sessionConnection(tab.id)?.hangupCall()
    }
  }, [tab.id])


  // Collapse the toolbar into menus when its content would not fit. Expand
  // again only once there is room for the width it needed while expanded, so
  // the two states do not flip back and forth at the boundary.
  useEffect(() => {
    if (!quickOpen) return
    const bar = quickBarRef.current
    if (!bar) return
    const measure = () => {
      if (!compactBar) {
        const needed = bar.scrollWidth
        if (needed > 0) expandedBarWidth.current = needed
        if (needed > bar.clientWidth + 2) setCompactBar(true)
        return
      }
      if (expandedBarWidth.current > 0 &&
          bar.clientWidth >= expandedBarWidth.current) {
        setCompactBar(false)
      }
    }
    const observer = new ResizeObserver(measure)
    observer.observe(bar)
    measure()
    return () => observer.disconnect()
  }, [compactBar, quickOpen])

  // A file dropped on the session goes straight to the remote folder the file
  // panel is showing (or the one remembered from last time). The drawer has its
  // own drop zone for staging a local list; this one is the shortcut.
  type SurfaceDrag = ReactDragEvent<HTMLDivElement>
  const dragHasFiles = (event: SurfaceDrag) =>
    Array.from(event.dataTransfer?.types ?? []).includes('Files')
  const dragOverPanel = (target: EventTarget | null) =>
    target instanceof Element && target.closest('[data-file-drop]') !== null

  const onSessionDragEnter = (event: SurfaceDrag) => {
    if (!connection() || !dragHasFiles(event)) return
    if (dragOverPanel(event.target)) return
    event.preventDefault()
    dropDepth.current += 1
    setDropActive(true)
  }

  const onSessionDragOver = (event: SurfaceDrag) => {
    if (!connection() || !dragHasFiles(event)) return
    if (dragOverPanel(event.target)) return
    event.preventDefault()
    if (event.dataTransfer) event.dataTransfer.dropEffect = 'copy'
    setDropActive(true)
  }

  const onSessionDragLeave = (event: SurfaceDrag) => {
    if (dragOverPanel(event.target)) return
    // dragenter/dragleave fire per child; count them so moving over a button
    // inside the picture does not flicker the overlay off.
    dropDepth.current = Math.max(0, dropDepth.current - 1)
    if (dropDepth.current === 0) setDropActive(false)
  }

  const onSessionDrop = (event: SurfaceDrag) => {
    if (!connection() || !event.dataTransfer) return
    if (dragOverPanel(event.target)) return
    event.preventDefault()
    event.stopPropagation()
    dropDepth.current = 0
    setDropActive(false)
    void collectDropEntries(event.dataTransfer).then(stageRemoteDrop)
  }

  // The expanded quick bar collapses when focus or the pointer moves outside.
  useEffect(() => {
    if (!quickOpen || barPinned) return
    const onPointerDown = (event: PointerEvent) => {
      const target = event.target as Element | null
      // A menu is portalled to the body: it is outside the bar's DOM but still
      // part of the toolbar, and closing here would unmount it mid-click.
      if (target?.closest?.('[data-toolbar-menu]')) return
      if (!quickBarRef.current?.contains(target as Node | null)) {
        setQuickOpen(false)
      }
    }
    const onKeyDown = (event: KeyboardEvent) => {
      if (event.key === 'Escape') setQuickOpen(false)
    }
    document.addEventListener('pointerdown', onPointerDown, true)
    document.addEventListener('keydown', onKeyDown)
    return () => {
      document.removeEventListener('pointerdown', onPointerDown, true)
      document.removeEventListener('keydown', onKeyDown)
    }
  }, [quickOpen, barPinned])

  // In 1:1 mode the image can be larger than the window. Keep scrolling while
  // the pointer rests near an edge, so panning follows the mouse.
  useEffect(() => {
    if (displayMode !== 'actual') {
      panPointer.current = null
      return
    }
    const timer = window.setInterval(() => {
      const element = surfaceRef.current
      const point = panPointer.current
      if (!element || !point || virtualMouse) return
      const rect = element.getBoundingClientRect()
      const margin = 48
      const step = 16
      let dx = 0
      let dy = 0
      if (point.x < rect.left + margin) dx = -step
      else if (point.x > rect.right - margin) dx = step
      if (point.y < rect.top + margin) dy = -step
      else if (point.y > rect.bottom - margin) dy = step
      if (dx !== 0 || dy !== 0) element.scrollBy(dx, dy)
    }, 16)
    return () => window.clearInterval(timer)
  }, [displayMode, virtualMouse])

  // Keep the controllers' view of the link fresh without restarting their
  // intervals on every stats patch.
  useEffect(() => {
    statsRef.current = tab.stats
  }, [tab.stats])

  useEffect(() => {
    hostRef.current = {
      fps: tab.hostFps ?? 0,
      buildMs: tab.hostBuildMs ?? 0,
    }
  }, [tab.hostFps, tab.hostBuildMs])

  useEffect(() => {
    targetFpsRef.current = effectiveTargetFps
  }, [effectiveTargetFps])

  // Keep the plan and the adapted target in step. A new preset starts at its
  // own resting rate; an automatic tier change only clamps the current target
  // into the new window, so a downgrade does not immediately raise the rate.
  useEffect(() => {
    const userChoice = presetRef.current !== presetId
    presetRef.current = presetId
    resolvedModeRef.current = resolvedMode
    if (advancedQuality) {
      // The advanced slider is the user's explicit rate. Pin the whole plan
      // window to it so the load controller cannot walk it back down (the
      // host's encoder still reports honestly through `actual`). The rendered
      // rate comes from `effectiveTargetFps`, so no state copy is needed.
      planRef.current = {
        min: advancedFps,
        floor: advancedFps,
        max: advancedFps,
        start: advancedFps,
      }
      fpsState.current = {
        target: advancedFps,
        good: 0,
        bad: 0,
        lastChange: performance.now(),
      }
      return
    }
    const plan = presetFpsPlan(presetId, resolvedMode)
    planRef.current = plan
    let next: number
    if (userChoice) {
      next = plan.start
      fpsState.current = {
        target: next,
        good: 0,
        bad: 0,
        lastChange: performance.now(),
      }
    } else {
      next = Math.min(plan.max, Math.max(plan.min, fpsState.current.target))
      fpsState.current.target = next
      fpsState.current.good = 0
      fpsState.current.bad = 0
    }
    setTargetFps((current) => (current === next ? current : next))
  }, [presetId, resolvedMode, advancedQuality, advancedFps])

  // Send the viewer-owned preset. SessionConnection holds the first one until
  // the welcome, so the host starts on this tier before the first frame; later
  // changes are coalesced there. A host reply is never fed back in here, which
  // is what stopped the selector from snapping back.
  const lastSentPreset = useRef<string | null>(null)
  // The advanced panel changes on every slider pixel, so it debounces before
  // touching the encoder. Kept out of React so the acceptance test can drive
  // the same helper with a fake clock.
  const advancedPump =
    useRef<ReturnType<typeof createAdvancedPresetPump> | null>(null)
  // Created in an effect (not during render) so the send callback may read
  // the last-sent ref and the live store without React ref rules.
  useEffect(() => {
    advancedPump.current = createAdvancedPresetPump((message) => {
      lastSentPreset.current = JSON.stringify(message)
      const conn = sessionConnection(tab.id)
      if (!conn) return
      conn.setSessionPreset(message)
      const live = useAppStore
        .getState()
        .tabs.some((item) => item.id === tab.id && item.phase === 'live')
      if (live) conn.requestKeyframe()
    })
    return () => {
      advancedPump.current?.cancel()
      advancedPump.current = null
    }
  }, [tab.id])
  useEffect(() => {
    const conn = connection()
    if (!conn) return
    if (advancedQuality) {
      const message = advancedPresetMessage(advancedParams)
      const wire = JSON.stringify(message)
      if (lastSentPreset.current === wire) {
        // The drag returned to the value that is already on the host; drop a
        // timer left over from the intermediate value.
        advancedPump.current?.cancel()
        return
      }
      advancedPump.current?.update(message)
      return
    }
    advancedPump.current?.cancel()
    const message = presetMessage(presetId, targetFps)
    const wire = JSON.stringify(message)
    if (lastSentPreset.current === wire) return
    lastSentPreset.current = wire
    conn.setSessionPreset(message)
    // A preset change can also change the tile format (turbo is gray8), so a
    // full picture is needed; the host forces its own keyframe as well.
    if (tab.phase === 'live') conn.requestKeyframe()
  }, [
    tab.phase,
    tab.id,
    connection,
    presetId,
    targetFps,
    advancedQuality,
    advancedParams,
    advancedPump,
  ])

  // Auto quality: only the explicit "auto" preset may adapt. The link picks
  // the image tier; the frame rate has its own controller below. A tier is
  // lowered only once the rate is already at the tier's floor, and raised
  // when the link is healthy with headroom.
  useEffect(() => {
    if (tab.phase !== 'live' || presetId !== 'auto' || advancedQuality) {
      // Remember the preset we left so re-entering auto starts fresh. The
      // advanced panel is explicit: it never lets the auto ladder move it.
      autoModeRef.current = presetId
      return
    }
    if (autoModeRef.current !== presetId) {
      autoModeRef.current = presetId
      autoRef.current = { tier: null, streak: 0, lastChange: 0 }
    }
    const timer = window.setInterval(() => {
      // A hidden window does not pull frames, so it must not drive the
      // host-global preset from a stale picture of the link.
      if (document.visibilityState === 'hidden') return
      const stats = statsRef.current
      const latency = stats.latencyMs
      const wireFps = stats.wireFps
      const bandwidth = stats.bytesPerSec
      // Compare the completed pull rate with the rate we asked for, so a
      // deliberately low target is not mistaken for a struggling link.
      const target = targetFpsRef.current
      const floor = planRef.current.floor
      const underrunning =
        wireFps > 0 && wireFps < Math.max(3, target * 0.5)
      const bad =
        (latency !== null && latency > 300) ||
        underrunning ||
        stats.dropped > 5
      const good =
        latency !== null &&
        latency < 90 &&
        stats.dropped === 0 &&
        wireFps >= Math.min(12, target)

      // Auto never picks the grayscale turbo preset: flipping the whole
      // picture between monochrome and colour every few seconds is far more
      // jarring than a lower frame rate. Turbo stays a manual choice; auto
      // moves between the colour tiers only.
      const order: ResolvedQuality[] = ['smooth', 'balanced', 'quality']
      const index = order.indexOf(resolvedMode)
      let tier = resolvedMode
      if (bad && target <= floor && index > 0) {
        tier = order[index - 1]!
      } else if (
        good &&
        index >= 0 &&
        index < order.length - 1 &&
        bandwidth < 12 * 1024 * 1024
      ) {
        tier = order[index + 1]!
      }

      const state = autoRef.current
      if (tier === resolvedMode) {
        state.tier = null
        state.streak = 0
        return
      }
      if (state.tier === tier) {
        state.streak += 1
      } else {
        state.tier = tier
        state.streak = 1
      }
      // Slow, asymmetric hysteresis: three bad samples to step down, five
      // good ones to step back up, with a long dwell so a marginal link
      // cannot make the picture change tiers every few seconds.
      const now = performance.now()
      const downgrade = order.indexOf(tier) < order.indexOf(resolvedMode)
      const needed = downgrade ? 3 : 5
      const dwell = downgrade ? 6000 : 10000
      if (state.streak >= needed && now - state.lastChange >= dwell) {
        state.lastChange = now
        state.tier = null
        state.streak = 0
        setAutoTier(tier)
      }
    }, 1000)
    return () => window.clearInterval(timer)
  }, [tab.phase, tab.id, presetId, resolvedMode, advancedQuality])

  // Average frame rate. The configured rate is the goal; the controller only
  // leaves it when the host cannot encode fast enough (its reported build
  // time) or the link cannot carry it (latency, drops, unanswered pulls).
  // Reduction is quick and recovery is slow, so a burst cannot make the rate
  // oscillate.
  useEffect(() => {
    // Advanced mode has an explicit fps slider. Do not let the load controller
    // fight the user's setting; the host still reports its real build time.
    if (tab.phase !== 'live' || advancedQuality) return
    const timer = window.setInterval(() => {
      if (document.visibilityState === 'hidden') return
      const plan = planRef.current
      const state = fpsState.current
      const target = state.target
      const stats = statsRef.current
      const host = hostRef.current
      const intervalMs = 1000 / Math.max(1, target)
      // 85 % of the frame budget; the rest covers grabbing and sending.
      const cpuCeiling =
        host.buildMs > 0
          ? Math.max(MIN_FPS, Math.floor(850 / host.buildMs))
          : Number.POSITIVE_INFINITY
      const latencyBad = stats.latencyMs !== null && stats.latencyMs > 220
      const dropBad = stats.dropped > 2
      const underrun =
        stats.wireFps > 0 && stats.wireFps < Math.max(3, target * 0.6)
      const cpuBad = cpuCeiling < target
      const bad = latencyBad || dropBad || underrun || cpuBad
      // Matching the ceiling used above, so a rate that exactly fits the
      // encoder counts as healthy instead of oscillating around it.
      const good =
        !bad &&
        (stats.latencyMs === null || stats.latencyMs < 110) &&
        (host.buildMs <= 0 || host.buildMs <= 0.85 * intervalMs)
      const now = performance.now()
      if (bad) {
        state.good = 0
        state.bad += 1
        if (state.bad < 2 || now - state.lastChange < 1500) return
        let next = Math.max(plan.min, Math.floor(target * 0.75))
        // A link that only answers a fraction of the pulls has already told
        // us its ceiling; jumping straight there avoids a long staircase.
        if (underrun && stats.wireFps > 0) {
          next = Math.min(next, Math.max(plan.min, Math.floor(stats.wireFps)))
        }
        if (cpuBad) next = Math.min(next, cpuCeiling)
        next = Math.max(plan.min, Math.min(target - 1, next))
        if (next >= target) return
        state.target = next
        state.bad = 0
        state.lastChange = now
        setTargetFps(next)
      } else if (good) {
        state.bad = 0
        state.good += 1
        if (
          state.good < 4 ||
          target >= plan.max ||
          now - state.lastChange < 3000
        ) {
          return
        }
        // Never recover past what the encoder can actually sustain, and climb
        // proportionally: a fixed +5/+10 step overshot the link's proven rate
        // and made auto oscillate between 5 and 10 fps.
        const next = nextFpsUp(target, plan, cpuCeiling)
        if (next <= target) return
        state.target = next
        state.good = 0
        state.lastChange = now
        setTargetFps(next)
      } else {
        state.good = 0
        state.bad = 0
      }
    }, 1000)
    return () => window.clearInterval(timer)
  }, [tab.phase, tab.id, advancedQuality])

  // The remote cursor shape becomes the local pointer over the picture, so a
  // resize handle, a text caret, a link hand or the busy spinner looks the
  // same as on the host and the user can tell which control is under it. The
  // style sits on the surface element, so it only applies inside the remote
  // image; browsers cap cursor images at 128x128, and anything larger falls
  // back to the default arrow.
  const remoteCursorCss = useMemo(() => {
    const shape = tab.cursorShape
    if (!shape || shape.w <= 0 || shape.h <= 0) return undefined
    // Fall back to the local arrow when the remote pointer is hidden (a
    // fullscreen video hides it) or its bitmap paints nothing: mirroring a
    // blank cursor made the local pointer disappear entirely, and a frozen
    // session could leave it that way with nothing to click with.
    if (tab.cursorPosition && tab.cursorPosition.visible === false) {
      return undefined
    }
    let paints = false
    for (let i = 3; i < shape.rgba.length; i += 4) {
      if (shape.rgba[i] !== 0) {
        paints = true
        break
      }
    }
    if (!paints) return undefined
    // The host draws its cursor at native pixel size. When the picture is
    // scaled to fit the window, a native-size cursor looks oversized, so scale
    // it with the picture; 'actual' keeps 1:1 and browsers cap cursors at
    // 128x128, so anything larger falls back to the default arrow.
    const screenW = tab.frame?.screenW ?? welcome?.tiles.screen_w ?? 0
    const screenH = tab.frame?.screenH ?? welcome?.tiles.screen_h ?? 0
    let scaleX = 1
    let scaleY = 1
    if (displayMode === 'fill' && screenW > 0 && screenH > 0 &&
        surfaceSize.width > 0 && surfaceSize.height > 0) {
      scaleX = surfaceSize.width / screenW
      scaleY = surfaceSize.height / screenH
    } else if (screenW > 0 && screenH > 0 && surfaceSize.width > 0 &&
               surfaceSize.height > 0) {
      scaleX = scaleY = Math.min(surfaceSize.width / screenW,
                                 surfaceSize.height / screenH)
    }
    const width = Math.max(8, Math.round(shape.w * scaleX))
    const height = Math.max(8, Math.round(shape.h * scaleY))
    if (width > 128 || height > 128) return undefined

    const native = document.createElement('canvas')
    native.width = shape.w
    native.height = shape.h
    const nativeContext = native.getContext('2d')
    if (!nativeContext) return undefined
    const image = nativeContext.createImageData(shape.w, shape.h)
    image.data.set(shape.rgba)
    nativeContext.putImageData(image, 0, 0)

    let source = native
    if (width !== shape.w || height !== shape.h) {
      const scaled = document.createElement('canvas')
      scaled.width = width
      scaled.height = height
      const scaledContext = scaled.getContext('2d')
      if (!scaledContext) return undefined
      scaledContext.imageSmoothingEnabled = true
      scaledContext.drawImage(native, 0, 0, width, height)
      source = scaled
    }
    const hotspotX = Math.round(shape.hotspotX * (width / shape.w))
    const hotspotY = Math.round(shape.hotspotY * (height / shape.h))
    return `url("${source.toDataURL()}") ${hotspotX} ${hotspotY}, default`
  }, [tab.cursorShape, tab.cursorPosition?.visible, tab.frame?.screenW,
      tab.frame?.screenH, welcome, displayMode, surfaceSize.width,
      surfaceSize.height])

  useEffect(() => {
    const element = surfaceRef.current
    if (!element) return
    const update = () =>
      setSurfaceSize({
        width: element.clientWidth,
        height: element.clientHeight,
      })
    update()
    const observer = new ResizeObserver(update)
    observer.observe(element)
    return () => observer.disconnect()
  }, [])

  /// The rectangle the picture is painted into. TileCanvas sizes the canvas
  /// element to exactly the painted image (fit), the stretched area (fill) or
  /// its intrinsic size (actual), so its rect is the one rectangle that is
  /// correct in every mode. Scroll offsets in actual mode are already included
  /// in getBoundingClientRect(). Both pointer paths measure against it: the
  /// absolute one turns it into a position, the locked one into a fraction of
  /// the picture per browser pixel.
  const pictureRect = () => {
    const canvas = surfaceRef.current?.querySelector('canvas')
    const rect = canvas?.getBoundingClientRect()
    if (!rect || rect.width <= 0 || rect.height <= 0) return null
    return rect
  }

  const normalize = (
    clientX: number,
    clientY: number,
    buttonHeld = false,
  ) => {
    const rect = pictureRect()
    if (!rect) return null
    const nx = (clientX - rect.left) / rect.width
    const ny = (clientY - rect.top) / rect.height
    // Held buttons turn an out-of-picture move into an edge move instead of a
    // dropped event; see movePoint().
    return movePoint(nx, ny, buttonHeld)
  }

  /// Releases every button the host still believes is down. Pointer capture
  /// can end without a matching pointerup (cancel, lost capture, window
  /// blur), and a stuck drag button would eat the next gesture. The queue
  /// first flushes the last position, so the release lands where the pointer
  /// stopped instead of at the previous frame.
  const releasePressedButtons = () => {
    pointerInput().release(pressedButtons.current.drain())
  }

  // Pointer lock can end without us: Esc, the window losing focus, another
  // element taking the pointer. Whatever the reason, the frames after it
  // belong to the local pointer, so the queue is closed (not just emptied)
  // and any button still down is lifted on the host.
  useEffect(() => {
    const element = surfaceRef.current
    if (!element) return
    const sync = () => {
      const locked = document.pointerLockElement === element
      setPointerLocked(locked)
      if (locked) {
        // The gate was armed when the lock was requested (togglePointerLock);
        // it drops the renderer's warp move whenever it arrives.
        // A position queued for the next frame describes the unlocked pointer.
        // Sending it after the lock would drag the remote pointer to wherever
        // the hand last was, so the queue is dropped and a fresh one is made
        // if the lock ends.
        pointerQueue.current?.close()
        pointerQueue.current = null
        return
      }
      lockStart.current.disarm()
      relQueue.current?.close()
      relQueue.current = null
      releasePressedButtons()
    }
    document.addEventListener('pointerlockchange', sync)
    document.addEventListener('pointerlockerror', sync)
    return () => {
      document.removeEventListener('pointerlockchange', sync)
      document.removeEventListener('pointerlockerror', sync)
      if (document.pointerLockElement === element) document.exitPointerLock()
    }
  }, [surfaceMounted, tab.id])

  // Leaving control, losing the input backend (a reconnect to a host without
  // relative motion) or switching the trackpad on all mean the same thing: the
  // pointer must not stay locked to a session that is no longer taking it.
  useEffect(() => {
    if (document.pointerLockElement === null) return
    if (pointerLocked && tab.controlEnabled && inputAvailable &&
        welcome?.input_relative === true) {
      return
    }
    document.exitPointerLock()
  }, [
    pointerLocked,
    tab.controlEnabled,
    inputAvailable,
    welcome?.input_relative,
  ])

  const sendVirtualMove = () => {
    const point = virtualPos.current
    connection()?.sendInput({
      k: 'move',
      x: Number(point.x.toFixed(5)),
      y: Number(point.y.toFixed(5)),
    })
  }

  const sendVirtualClick = (button: number) => {
    sendVirtualMove()
    connection()?.sendInput({ k: 'button', button, down: true })
    connection()?.sendInput({ k: 'button', button, down: false })
  }

  const cancelLongPress = () => {
    if (longPressTimer.current !== null) {
      window.clearTimeout(longPressTimer.current)
      longPressTimer.current = null
    }
  }

  const touchCentroid = () => {
    let x = 0
    let y = 0
    for (const point of touchPoints.current.values()) {
      x += point.x
      y += point.y
    }
    const count = Math.max(1, touchPoints.current.size)
    return { x: x / count, y: y / count }
  }

  const toggleVirtualMouse = () => {
    if (!tab.controlEnabled) setControlEnabled(tab.id, true)
    if (!virtualMouse) {
      const screenW = tab.frame?.screenW || welcome?.tiles.screen_w || 0
      const screenH = tab.frame?.screenH || welcome?.tiles.screen_h || 0
      const cursor = tab.cursorPosition
      if (cursor && cursor.visible && screenW > 0 && screenH > 0) {
        virtualPos.current = {
          x: Math.min(1, Math.max(0, cursor.x / screenW)),
          y: Math.min(1, Math.max(0, cursor.y / screenH)),
        }
      } else {
        virtualPos.current = { x: 0.5, y: 0.5 }
      }
    }
    setVirtualMouse((value) => !value)
  }

  /// Ask for the pointer lock, or leave it. The request has to come from a
  /// user gesture, which is exactly what the click on this entry is; a
  /// refusal (a policy, or the browser wanting a re-press after Esc) surfaces
  /// as `pointerlockerror` and leaves the toggle off rather than pretending.
  const togglePointerLock = () => {
    if (pointerLocked || document.pointerLockElement !== null) {
      document.exitPointerLock()
      return
    }
    if (!tab.controlEnabled) setControlEnabled(tab.id, true)
    if (virtualMouse) setVirtualMouse(false)
    const element = surfaceRef.current
    if (!element) return
    // Armed before the request: the renderer can deliver the warp's move
    // before the pointerlockchange event is handled (the probe measured it
    // arriving with that first move), and the gate has to be waiting for it.
    lockStart.current.arm()
    const request = element.requestPointerLock() as unknown
    if (request && typeof (request as Promise<void>).catch === 'function') {
      ;(request as Promise<void>).catch(() => setPointerLocked(false))
    }
  }

  /// Give the keyboard to the remote picture. With IME mode the hidden input
  /// takes the focus so the browser composes locally; otherwise the surface
  /// itself is enough because keys are forwarded by position.
  const focusRemoteKeyboard = () => {
    if (textInputEnabled && keyboardRef.current) {
      keyboardRef.current.focus({ preventScroll: true })
      return
    }
    surfaceRef.current?.focus({ preventScroll: true })
  }

  const openKeyboard = () => {
    if (!tab.controlEnabled) setControlEnabled(tab.id, true)
    focusRemoteKeyboard()
  }

  /// Send committed IME text as one or more `{k:"text"}` events. The host
  /// rejects a single event above 4096 UTF-8 bytes, so a long commit is
  /// split rather than dropped. The hidden input belongs to the remote
  /// picture, so it passes the same focus/visibility gates as physical keys.
  const sendCommittedText = (text: string) => {
    if (!text || !textInputEnabled || !inputAvailable) return
    const conn = connection()
    if (!conn) return
    const state = useAppStore.getState()
    if (
      !shouldForwardKeys({
        hasFocus: document.hasFocus(),
        visible: document.visibilityState === 'visible',
        controlEnabled: tab.controlEnabled,
        localTarget: false,
        settingsOpen: state.settingsOpen,
        localPanelOpen: state.qualityPanelOpen,
        remotePictureHover:
          keyboardGrabApplicable() && state.keyboardGrab
            ? pointerInSurface.current
            : undefined,
      })
    ) {
      return
    }
    for (const chunk of splitImeText(text)) {
      conn.sendInput({ k: 'text', text: chunk })
    }
  }

  const toggleAudio = () => {
    const conn = connection()
    if (!conn) return
    if (audioOn) {
      audioMutedRef.current = true
      conn.stopAudio()
      setAudioOn(false)
      return
    }
    if (!welcome?.audio_format) return
    audioMutedRef.current = false
    conn.setAudioVolume(audioVolume)
    conn.startAudio()
    setAudioOn(conn.audioActive())
  }

  const changeAudioVolume = (value: number) => {
    setAudioVolume(value)
    connection()?.setAudioVolume(value)
  }

  const toggleFullscreen = useCallback(() => {
    const next = !isFullscreen
    if (next) {
      // Session fullscreen is the remote picture alone. The native window is
      // also fullscreen so no OS border or taskbar is visible; the in-page
      // chrome (toolbar, tab bar) is hidden by `immersive`. On touch devices
      // the toolbar collapses to its edge badge.
      setMobileToolsOpen(false)
      setImmersive(true)
      if (shellInfo.enabled) setWindowFullscreen(true)
      else
        void sessionRootRef.current
          ?.requestFullscreen()
          .catch(() => undefined)
    } else {
      setImmersive(false)
      if (shellInfo.enabled) setWindowFullscreen(false)
      else if (document.fullscreenElement) void document.exitFullscreen()
    }
    // The window manager resizes the WebView asynchronously. Re-measure once
    // more after the allocation has settled so the canvas and cursor overlay
    // use the new surface size immediately.
    window.setTimeout(() => {
      window.dispatchEvent(new Event('resize'))
      const element = surfaceRef.current
      if (element) {
        setSurfaceSize({
          width: element.clientWidth,
          height: element.clientHeight,
        })
      }
    }, 200)
  }, [isFullscreen, setImmersive, setWindowFullscreen, setMobileToolsOpen])

  // Esc leaves immersive mode, unless input control is on: then Esc belongs
  // to the remote application.
  useEffect(() => {
    // While the floating toolbar is open Esc dismisses it first, exactly like
    // the quick bar outside fullscreen.
    if (!isFullscreen || quickOpen || tab.controlEnabled) return
    const onKey = (event: KeyboardEvent) => {
      if (event.key !== 'Escape') return
      event.preventDefault()
      toggleFullscreen()
    }
    window.addEventListener('keydown', onKey, true)
    return () => window.removeEventListener('keydown', onKey, true)
  }, [isFullscreen, quickOpen, tab.controlEnabled, toggleFullscreen])

  // Mobile fullscreen means landscape. The lock has to wait for the
  // fullscreen transition; iOS Safari does not implement it and the request
  // stays a no-op there.
  useEffect(() => {
    if (!isFullscreen) {
      unlockScreenOrientation()
      return
    }
    if (!touchDevice) return
    const timer = window.setTimeout(lockLandscapeOrientation, 250)
    return () => window.clearTimeout(timer)
  }, [isFullscreen, touchDevice])

  useEffect(() => () => unlockScreenOrientation(), [])

  // Leaving the session (tab closed, disconnect) must not leave the window in
  // fullscreen or the chrome hidden.
  useEffect(() => {
    return () => {
      if (useAppStore.getState().immersive) {
        setImmersive(false)
        setWindowFullscreen(false)
      }
    }
  }, [setImmersive, setWindowFullscreen])

  const changeDisplayMode = (mode: DisplayMode) => {
    setDisplayMode(mode)
    if (!barPinned) setQuickOpen(false)
  }

  const quickHandleDown = (event: ReactPointerEvent<HTMLButtonElement>) => {
    const surface = surfaceRef.current
    if (!surface) return
    event.preventDefault()
    event.stopPropagation()
    const rect = surface.getBoundingClientRect()
    const position = quickPos ?? {
      x: Math.max(4, rect.width / 2 - 18),
      y: 12,
    }
    quickDrag.current = {
      offsetX: event.clientX - rect.left - position.x,
      offsetY: event.clientY - rect.top - position.y,
      startX: event.clientX,
      startY: event.clientY,
      moved: false,
    }
    setQuickPos(position)
    event.currentTarget.setPointerCapture(event.pointerId)
  }

  const quickHandleMove = (event: ReactPointerEvent<HTMLButtonElement>) => {
    const drag = quickDrag.current
    const surface = surfaceRef.current
    if (!drag || !surface) return
    const rect = surface.getBoundingClientRect()
    if (
      Math.hypot(event.clientX - drag.startX, event.clientY - drag.startY) > 5
    ) {
      drag.moved = true
    }
    setQuickPos({
      x: Math.min(
        Math.max(event.clientX - rect.left - drag.offsetX, 4),
        Math.max(4, rect.width - 40),
      ),
      y: Math.min(
        Math.max(event.clientY - rect.top - drag.offsetY, 4),
        Math.max(4, rect.height - 40),
      ),
    })
  }

  const quickHandleUp = () => {
    const drag = quickDrag.current
    quickDrag.current = null
    if (!drag?.moved) return
    quickSuppressClick.current = true
    window.setTimeout(() => {
      quickSuppressClick.current = false
    }, 0)
  }


  const callHandleDown = (event: ReactPointerEvent<HTMLButtonElement>) => {
    const surface = surfaceRef.current
    const bar = callBarRef.current
    if (!surface || !bar) return
    event.preventDefault()
    event.stopPropagation()
    const rect = surface.getBoundingClientRect()
    const barRect = bar.getBoundingClientRect()
    const position = callPos ?? {
      x: barRect.left - rect.left,
      y: barRect.top - rect.top,
    }
    callDrag.current = {
      offsetX: event.clientX - rect.left - position.x,
      offsetY: event.clientY - rect.top - position.y,
      startX: event.clientX,
      startY: event.clientY,
      moved: false,
    }
    setCallPos(position)
    event.currentTarget.setPointerCapture(event.pointerId)
  }

  const callHandleMove = (event: ReactPointerEvent<HTMLButtonElement>) => {
    const drag = callDrag.current
    const surface = surfaceRef.current
    const bar = callBarRef.current
    if (!drag || !surface || !bar) return
    if (
      !drag.moved &&
      Math.hypot(event.clientX - drag.startX, event.clientY - drag.startY) > 4
    ) {
      drag.moved = true
    }
    const rect = surface.getBoundingClientRect()
    const maxX = Math.max(4, rect.width - bar.offsetWidth - 4)
    const maxY = Math.max(4, rect.height - bar.offsetHeight - 4)
    setCallPos({
      x: Math.min(maxX, Math.max(4, event.clientX - rect.left - drag.offsetX)),
      y: Math.min(maxY, Math.max(4, event.clientY - rect.top - drag.offsetY)),
    })
  }

  const callHandleUp = () => {
    callDrag.current = null
  }

  const toggleQuickOpen = () => {
    if (quickSuppressClick.current) {
      quickSuppressClick.current = false
      return
    }
    setQuickOpen((value) => !value)
  }

  const quickHandlePos = {
    x: Math.min(
      quickPos?.x ?? Math.max(4, surfaceSize.width / 2 - 18),
      Math.max(4, surfaceSize.width - 40),
    ),
    y: Math.min(
      quickPos?.y ?? 12,
      Math.max(4, surfaceSize.height - 40),
    ),
  }

  const callBarPos = {
    x: Math.min(callPos?.x ?? 12, Math.max(4, surfaceSize.width - 280)),
    y: Math.min(callPos?.y ?? 56, Math.max(4, surfaceSize.height - 40)),
  }

  const mobileDockDown = (event: ReactPointerEvent<HTMLButtonElement>) => {
    const surface = surfaceRef.current
    const dock = mobileDockRef.current
    if (!surface || !dock) return
    event.preventDefault()
    event.stopPropagation()
    const rect = surface.getBoundingClientRect()
    const dockRect = dock.getBoundingClientRect()
    mobileDrag.current = {
      offsetX: event.clientX - dockRect.left,
      offsetY: event.clientY - dockRect.top,
      startX: event.clientX,
      startY: event.clientY,
    }
    setMobilePos({
      x: dockRect.left - rect.left,
      y: dockRect.top - rect.top,
    })
    event.currentTarget.setPointerCapture(event.pointerId)
  }

  const mobileDockMove = (event: ReactPointerEvent<HTMLButtonElement>) => {
    const drag = mobileDrag.current
    const surface = surfaceRef.current
    const dock = mobileDockRef.current
    if (!drag || !surface || !dock) return
    const rect = surface.getBoundingClientRect()
    const width = dock.offsetWidth
    const height = dock.offsetHeight
    setMobilePos({
      x: Math.min(
        Math.max(event.clientX - rect.left - drag.offsetX, 8),
        Math.max(8, rect.width - width - 8),
      ),
      y: Math.min(
        Math.max(event.clientY - rect.top - drag.offsetY, 8),
        Math.max(8, rect.height - height - 8),
      ),
    })
  }

  const mobileDockUp = (event: ReactPointerEvent<HTMLButtonElement>) => {
    const drag = mobileDrag.current
    const surface = surfaceRef.current
    const dock = mobileDockRef.current
    mobileDrag.current = null
    if (!drag || !surface || !dock) return
    const rect = surface.getBoundingClientRect()
    const width = dock.offsetWidth
    const height = dock.offsetHeight
    const x = event.clientX - rect.left - drag.offsetX
    const y = event.clientY - rect.top - drag.offsetY
    setMobilePos({
      x: Math.min(
        Math.max(x + width / 2 < rect.width / 2 ? 8 : rect.width - width - 8, 8),
        Math.max(8, rect.width - width - 8),
      ),
      y: Math.min(
        Math.max(y, 8),
        Math.max(8, rect.height - height - 8),
      ),
    })
  }

  const onTouchpadDown = (event: ReactPointerEvent<HTMLDivElement>) => {
    if (!tab.controlEnabled || !inputAvailable) return
    event.preventDefault()
    event.currentTarget.focus()
    event.currentTarget.setPointerCapture(event.pointerId)
    touchPoints.current.set(event.pointerId, {
      x: event.clientX,
      y: event.clientY,
    })

    if (touchPoints.current.size === 1) {
      touchStart.current = {
        time: Date.now(),
        x: event.clientX,
        y: event.clientY,
        moved: false,
      }
      suppressTap.current = false
      scrollAccum.current = { x: 0, y: 0 }
      lastCentroid.current = null
      cancelLongPress()
      longPressTimer.current = window.setTimeout(() => {
        longPressTimer.current = null
        if (touchPoints.current.size !== 1 || !touchStart.current ||
            touchStart.current.moved) {
          return
        }
        suppressTap.current = true
        sendVirtualClick(3)
        navigator.vibrate?.(12)
      }, 520)
    } else {
      cancelLongPress()
      suppressTap.current = true
      lastCentroid.current = touchCentroid()
      scrollAccum.current = { x: 0, y: 0 }
    }
  }

  const onTouchpadMove = (event: ReactPointerEvent<HTMLDivElement>) => {
    if (!tab.controlEnabled || !inputAvailable) return
    const point = touchPoints.current.get(event.pointerId)
    if (!point) return
    event.preventDefault()
    const dx = event.clientX - point.x
    const dy = event.clientY - point.y
    point.x = event.clientX
    point.y = event.clientY

    if (touchPoints.current.size >= 2) {
      const centroid = touchCentroid()
      if (lastCentroid.current) {
        scrollAccum.current.x += centroid.x - lastCentroid.current.x
        scrollAccum.current.y += centroid.y - lastCentroid.current.y
        const step = 14
        const notchesX = Math.trunc(scrollAccum.current.x / step)
        const notchesY = Math.trunc(scrollAccum.current.y / step)
        if (notchesX !== 0 || notchesY !== 0) {
          scrollAccum.current.x -= notchesX * step
          scrollAccum.current.y -= notchesY * step
          connection()?.sendInput({
            k: 'wheel',
            dx: -notchesX,
            dy: -notchesY,
          })
        }
      }
      lastCentroid.current = centroid
      return
    }

    const start = touchStart.current
    if (start && !start.moved) {
      const distance = Math.hypot(
        event.clientX - start.x,
        event.clientY - start.y,
      )
      if (distance > 6) {
        start.moved = true
        cancelLongPress()
      }
    }

    const rect = surfaceRef.current?.getBoundingClientRect()
    if (!rect) return
    const sensitivity = 1.7
    virtualPos.current = {
      x: Math.min(
        1,
        Math.max(
          0,
          virtualPos.current.x +
            (dx / Math.max(1, rect.width)) * sensitivity,
        ),
      ),
      y: Math.min(
        1,
        Math.max(
          0,
          virtualPos.current.y +
            (dy / Math.max(1, rect.height)) * sensitivity,
        ),
      ),
    }
    sendVirtualMove()
  }

  const onTouchpadUp = (event: ReactPointerEvent<HTMLDivElement>) => {
    if (!tab.controlEnabled) return
    if (event.currentTarget.hasPointerCapture(event.pointerId)) {
      event.currentTarget.releasePointerCapture(event.pointerId)
    }
    const start = touchStart.current
    touchPoints.current.delete(event.pointerId)
    cancelLongPress()

    if (touchPoints.current.size > 0) {
      lastCentroid.current = null
      return
    }

    if (
      start &&
      !start.moved &&
      !suppressTap.current &&
      Date.now() - start.time < 520
    ) {
      sendVirtualClick(1)
    }
    touchStart.current = null
    suppressTap.current = false
    lastCentroid.current = null
    scrollAccum.current = { x: 0, y: 0 }
  }

  const onTouchpadCancel = (event: ReactPointerEvent<HTMLDivElement>) => {
    touchPoints.current.delete(event.pointerId)
    cancelLongPress()
    if (touchPoints.current.size === 0) {
      touchStart.current = null
      suppressTap.current = false
      lastCentroid.current = null
      scrollAccum.current = { x: 0, y: 0 }
    }
  }

  /// Whether the picture owns the pointer lock, read from the DOM.
  ///
  /// The `pointerLocked` state lags one render behind the lock event, and a
  /// pointermove can arrive inside that gap. Deciding on the state there would
  /// take the absolute path for one event: the locked page has no position, so
  /// the client would send the stale clientX/Y and drag the remote pointer to
  /// where the hand happened to be when the lock was taken.
  const pointerHeld = () => {
    const element = surfaceRef.current
    return element !== null && document.pointerLockElement === element
  }

  /// A middle or right button pressed or released while the pointer is locked.
  ///
  /// Blink delivers `pointerdown`/`pointerup` only for the primary button once
  /// the pointer is locked: a middle or right press reaches the page as a bare
  /// `mousedown` (measured: the left click produced `pointerdown 0`, the other
  /// two produced no pointer event at all). Handling every button on the
  /// pointer path therefore dropped both gestures in a locked session -- the
  /// remote application never saw its context menu or its middle-click paste,
  /// while the browser showed a perfectly normal press. The primary button
  /// stays on the pointer path; these two take only the other buttons, so each
  /// press is still sent exactly once.
  const onLockedMouseButton = (
    event: ReactMouseEvent<HTMLDivElement>,
    down: boolean,
  ) => {
    if (event.button === 0 || !pointerHeld()) return
    if (!tab.controlEnabled || !inputAvailable) return
    // A locked page has no position to send, and the default action of the
    // press is the browser's (autoscroll on a middle click, a native menu on
    // a right click) -- neither belongs to the remote desktop.
    event.preventDefault()
    const button = remoteButton(event.button)
    if (button === null) return
    if (down) {
      pressedButtons.current.press(button)
      connection()?.sendInput({ k: 'button', button, down: true })
      return
    }
    if (!pressedButtons.current.release(button)) return
    connection()?.sendInput({ k: 'button', button, down: false })
  }

  const onPointerDown = (event: ReactPointerEvent<HTMLDivElement>) => {
    if (!tab.controlEnabled || !inputAvailable) return
    if (virtualMouse) {
      onTouchpadDown(event)
      return
    }
    if (pointerHeld()) {
      // The pointer is parked at the window edge while it is locked, so the
      // press travels as the button alone: a position would drag the host
      // cursor to that edge.
      focusRemoteKeyboard()
      setSurfaceFocused(true)
      pointerInSurface.current = true
      const button = remoteButton(event.button)
      if (button !== null) {
        pressedButtons.current.press(button)
        connection()?.sendInput({ k: 'button', button, down: true })
      }
      return
    }
    const point = normalize(event.clientX, event.clientY)
    if (!point) return
    event.preventDefault()
    // The hidden IME input is a child of the surface, so focusing it keeps
    // the picture's focus state (and the X11 grab) intact.
    focusRemoteKeyboard()
    setSurfaceFocused(true)
    pointerInSurface.current = true
    // focus() fires onFocus only when the surface was not already focused;
    // clicking after the local escape combo must re-arm the grab explicitly.
    if (grabEligible) setKeyboardGrab(true)
    event.currentTarget.setPointerCapture(event.pointerId)
    const button = remoteButton(event.button)
    if (button !== null) pressedButtons.current.press(button)
    // The press position and the button travel in one message, so the host
    // cannot apply the click at a stale hover position.
    pointerInput().press(point, button)
  }

  const onPointerUp = (event: ReactPointerEvent<HTMLDivElement>) => {
    // Issue #170: this must not return early when inputAvailable is false.
    // A drag can outlive the welcome that started it (a reconnect flips
    // input off mid-gesture); ending the gesture is not new input, so the
    // capture and the held buttons are released anyway. The queue drops the
    // events when the connection is gone.
    if (virtualMouse) {
      onTouchpadUp(event)
      releasePressedButtons()
      return
    }
    if (event.currentTarget.hasPointerCapture(event.pointerId)) {
      event.currentTarget.releasePointerCapture(event.pointerId)
    }
    // Release all of them, not just event.button: the drag may have started a
    // second button, and a button left down would stick on the host.
    releasePressedButtons()
  }

  const onPointerCancel = (event: ReactPointerEvent<HTMLDivElement>) => {
    if (virtualMouse) onTouchpadCancel(event)
    if (event.currentTarget.hasPointerCapture(event.pointerId)) {
      event.currentTarget.releasePointerCapture(event.pointerId)
    }
    // A cancelled gesture never delivers its pointerup.
    releasePressedButtons()
  }

  const onLostPointerCapture = (event: ReactPointerEvent<HTMLDivElement>) => {
    // A pointerup/cancel already drained the set, and this notification
    // follows it; there is nothing left to release.
    if (pressedButtons.current.size === 0) return
    // Capture can also be lost while the button is still down (the surface
    // was re-created, or the browser dropped the capture). Without capture
    // the moves stop arriving and the host drag freezes. Take it back while
    // the pointer is still pressed; if that is impossible, the button cannot
    // be released by a pointerup any more, so send the release ourselves
    // instead of leaving the host stuck in a drag.
    if (event.buttons !== 0) {
      try {
        event.currentTarget.setPointerCapture(event.pointerId)
        return
      } catch {
        // The pointer is no longer active (the browser already ended it).
      }
    }
    releasePressedButtons()
  }

  const onPointerMove = (event: ReactPointerEvent<HTMLDivElement>) => {
    // A move that reaches the surface proves the pointer is over the picture,
    // even when no pointerenter was delivered (e.g. it was already there when
    // the first frame mounted).
    pointerInSurface.current = true
    if (pointerHeld()) {
      // Locked: clientX/clientY are frozen at the last position, so they say
      // nothing about where the remote pointer should go. The movement the
      // browser reports is the whole gesture, converted to a fraction of the
      // painted picture (the host's `rel` takes 1.0 as the full width/height).
      if (!tab.controlEnabled || !inputAvailable) return
      // The first move after the lock is the renderer's warp to the centre of
      // the locked element, not motion by the hand; forwarding it moves the
      // remote pointer the moment the lock is taken.
      if (lockStart.current.consume()) return
      const rect = pictureRect()
      if (!rect) return
      relativeInput().move(
        event.movementX / rect.width,
        event.movementY / rect.height,
      )
      return
    }
    // One pointer event feeds both paths: the remote mouse and the local
    // overlay proximity test (rAF-throttled, so no second hit-test per frame).
    watermarkProximity.onPointerMove(event)
    if (!tab.controlEnabled || !inputAvailable) return
    if (virtualMouse) {
      onTouchpadMove(event)
      return
    }
    if (displayMode === 'actual') {
      panPointer.current = { x: event.clientX, y: event.clientY }
    }
    const point = normalize(
      event.clientX,
      event.clientY,
      pressedButtons.current.size > 0,
    )
    if (!point) return
    // Several moves in one frame collapse to the last position. This is what
    // keeps a fast drag from queueing a message per event ahead of video.
    pointerInput().move(point)
  }

  useEffect(() => {
    const element = surfaceRef.current
    if (!element || !tab.controlEnabled || !inputAvailable) return
    const onWheel = (event: WheelEvent) => {
      // In 1:1 mode the wheel scrolls the local oversized image; sending it to
      // the remote as well would defeat the purpose of that mode.
      if (displayMode === 'actual') return
      event.preventDefault()
      // A trackpad reports pixels a few at a time. Accumulate them into whole
      // notches (line/page modes are already whole units) instead of turning
      // every event into one notch. Shift+wheel is horizontal.
      const { dx, dy } = wheelNotches(wheelAccum.current, event)
      if (dx !== 0 || dy !== 0) connection()?.sendInput({ k: 'wheel', dx, dy })
    }
    element.addEventListener('wheel', onWheel, { passive: false })
    return () => element.removeEventListener('wheel', onWheel)
  }, [tab.controlEnabled, inputAvailable, tab.id, connection, displayMode])

  useEffect(() => {
    if (!tab.controlEnabled) return
    const keys = pressedKeys.current
    const buttons = pressedButtons.current
    const codeFor = (event: KeyboardEvent) =>
      normalizeKeyCode(
        event.code && event.code !== 'Unidentified'
          ? event.code
          : keyToCode(event.key, event.location),
      )
    // While the local IME owns the composition, key events are input to the
    // IME, not remote keys. The legacy keyCode 229 and `Process` cover the
    // first keystroke that starts a composition before `isComposing` flips.
    const isImeEvent = (event: KeyboardEvent) =>
      event.isComposing || event.keyCode === 229 || event.key === 'Process'
    // Only the window that owns the pointer/keyboard may drive the host: a
    // hidden tab or an unfocused window keeps every key local. Local form
    // fields and open dialogs keep the existing local behaviour.
    const forwardState = (target: EventTarget | null) => ({
      hasFocus: document.hasFocus(),
      visible: document.visibilityState === 'visible',
      controlEnabled: tab.controlEnabled,
      localTarget: isLocalInputTarget(target),
      settingsOpen: useAppStore.getState().settingsOpen,
      localPanelOpen: useAppStore.getState().qualityPanelOpen,
      // The Linux shell releases the grab when the pointer leaves the picture;
      // stop forwarding at the same moment so those keys are truly local.
      // Windows, macOS and the plain web page keep their old behaviour.
      remotePictureHover:
        keyboardGrabApplicable() && useAppStore.getState().keyboardGrab
          ? pointerInSurface.current
          : undefined,
    })
    const down = (event: KeyboardEvent) => {
      if (event.repeat || isImeEvent(event)) return
      if (!shouldForwardKeys(forwardState(event.target))) return
      const code = codeFor(event)
      if (!code) return
      // A physical Win key is the other first-use trigger: the shell's grab
      // is what lets it reach the remote at all. Ask once, then keep
      // forwarding this press as usual.
      if (code === 'MetaLeft' || code === 'MetaRight') {
        const state = useAppStore.getState()
        if (shouldAskComboForward({
          applicable: keyboardGrabApplicable() && keyboardGrabAvailable(),
          enabled: state.keyboardGrab,
          asked: state.comboForwardAsked,
          answeredThisSession: state.comboForwardAnswered,
        })) {
          setComboPrompt({ combo: null, remember: true })
        }
      }
      event.preventDefault()
      keys.add(code)
      // The host cannot see this keyboard's lock keys. Send them with the key
      // when they changed, so CapsLock and keypad digits mean the same thing
      // on both sides; an unchanged state adds nothing to the wire.
      const locks = readKeyboardLocks(event)
      const payload: Record<string, unknown> = { k: 'key', code, down: true }
      if (locks && locksChanged(keyboardLocks.current, locks)) {
        payload.caps = locks.caps
        payload.num = locks.num
      }
      if (locks) keyboardLocks.current = locks
      connection()?.sendInput(payload)
    }
    const up = (event: KeyboardEvent) => {
      if (isImeEvent(event)) return
      const code = codeFor(event)
      if (!code) return
      const held = keys.has(code)
      // A remote key may be released after focus moved into a local field or
      // a dialog opened; still release it so the remote does not keep it held
      // down. A keyup from a background window is not new input, though: blur
      // already released everything and nothing is sent from here.
      if (!held && !shouldForwardKeys(forwardState(event.target))) return
      if (!document.hasFocus() || document.visibilityState !== 'visible') {
        keys.delete(code)
        return
      }
      event.preventDefault()
      keys.delete(code)
      connection()?.sendInput({ k: 'key', code, down: false })
    }
    const releaseAll = () => {
      for (const code of keys) {
        connection()?.sendInput({ k: 'key', code, down: false })
      }
      keys.clear()
      // The host restored its own lock keys when the session stopped holding
      // input, so the next key has to report this keyboard's state again.
      keyboardLocks.current = null
      // Flush the last position and lift every held button in one batch.
      pointerInput().release(buttons.drain())
    }
    // The shell's escape combo (Ctrl+Alt+Shift+Escape) swallows the Escape
    // key, so without this the remote would keep the modifiers held. The
    // shell calls it whenever it drops the grab.
    ;(window as unknown as { __molinkReleaseKeys?: () => void })
      .__molinkReleaseKeys = releaseAll
    // Sending the window to the background must release what it was holding.
    // The host would otherwise keep Ctrl/Alt down until the tab comes back.
    const onVisibility = () => {
      if (document.visibilityState === 'hidden') releaseAll()
    }
    // Capture phase: a focused local widget or a stopPropagation() elsewhere
    // in the page must not swallow remote keys. The target guard above keeps
    // chat/settings typing local.
    window.addEventListener('keydown', down, true)
    window.addEventListener('keyup', up, true)
    window.addEventListener('blur', releaseAll)
    document.addEventListener('visibilitychange', onVisibility)
    return () => {
      window.removeEventListener('keydown', down, true)
      window.removeEventListener('keyup', up, true)
      window.removeEventListener('blur', releaseAll)
      document.removeEventListener('visibilitychange', onVisibility)
      // Release anything still held on the host, but keep the user's control
      // choice: this effect also unwinds when the view is unmounted for a tab
      // switch, and turning control off there made every switch lose it.
      releaseAll()
      // The release above used the queue; stop its frame callback from
      // sending anything after the view (or control) is gone. pointerInput()
      // builds a fresh queue if control comes back.
      pointerQueue.current?.close()
      const bridge = window as unknown as { __molinkReleaseKeys?: () => void }
      if (bridge.__molinkReleaseKeys === releaseAll) {
        delete bridge.__molinkReleaseKeys
      }
    }
  }, [tab.controlEnabled, tab.id, connection, pointerInput])

  // Keyboard capture is global, but focusing the surface when control starts
  // (or when the window regains focus) keeps the remote page the active
  // target and avoids keys landing on the surrounding chrome.
  useEffect(() => {
    if (!tab.controlEnabled) return
    const focusSurface = () => {
      const surface = surfaceRef.current
      if (!surface) return
      const active = document.activeElement
      if (active === null || active === document.body) {
        surface.focus({ preventScroll: true })
      }
    }
    focusSurface()
    const timer = window.setTimeout(focusSurface, 100)
    window.addEventListener('focus', focusSurface)
    return () => {
      window.clearTimeout(timer)
      window.removeEventListener('focus', focusSurface)
    }
  }, [tab.controlEnabled, tab.id])

  // X11 grab follows the remote picture's focus. The shell releases on its own
  // on blur/minimize/unmap; this keeps the page's request in step and covers
  // opening settings, a tab switch or a hidden window.
  useEffect(() => {
    if (!grabWanted) {
      setKeyboardGrab(false)
      return
    }
    if (!document.hasFocus() || document.visibilityState !== 'visible') {
      setKeyboardGrab(false)
      return
    }
    setKeyboardGrab(true)
    const onFocus = () => setKeyboardGrab(true)
    const onVisibility = () => {
      setKeyboardGrab(document.visibilityState === 'visible')
    }
    window.addEventListener('focus', onFocus)
    document.addEventListener('visibilitychange', onVisibility)
    // No window-blur release: the shell sees the focus loss and drops the grab
    // itself after its 300 ms debounce, which is what keeps the grab from
    // collapsing on X11's immediate post-grab focus flicker. Keys already stop
    // going remote because the forwarding effect checks document.hasFocus().
    return () => {
      window.removeEventListener('focus', onFocus)
      document.removeEventListener('visibilitychange', onVisibility)
      setKeyboardGrab(false)
    }
  }, [grabWanted])

  // A tab switch unmounts this view; never leave the desktop keyboard grabbed.
  useEffect(() => () => setKeyboardGrab(false), [])

  // The shell keeps the X11 grab only while the pointer is over the remote
  // picture. Publish that rectangle whenever the layout, scrolling or window
  // size moves it; the shell combines it with the live pointer position and
  // releases the grab as soon as the pointer leaves.
  useEffect(() => {
    if (!keyboardGrabApplicable() || !surfaceMounted) return
    const surface = surfaceRef.current
    if (!surface) return
    let lastRect = ''
    const publish = () => {
      const rect = surface.getBoundingClientRect()
      // The pointer may already be over the picture when the first frame
      // mounts, in which case no pointerenter is delivered.
      pointerInSurface.current = surface.matches(':hover')
      // Scroll events can fire many times per second while the rect is
      // unchanged; only a real move needs a bridge message.
      const key = `${rect.left},${rect.top},${rect.width},${rect.height}`
      if (key === lastRect) return
      lastRect = key
      setKeyboardGrabSurface({
        x: rect.left,
        y: rect.top,
        width: rect.width,
        height: rect.height,
      })
    }
    publish()
    const observer =
      typeof ResizeObserver === 'undefined' ? null : new ResizeObserver(publish)
    observer?.observe(surface)
    window.addEventListener('resize', publish)
    window.addEventListener('scroll', publish, true)
    return () => {
      observer?.disconnect()
      window.removeEventListener('resize', publish)
      window.removeEventListener('scroll', publish, true)
    }
  }, [surfaceMounted, tab.id])

  // The shell releases the grab on Ctrl+Alt+Shift+Escape; show the matching
  // local notice so it is clear the keyboard went back to the desktop.
  useEffect(
    () =>
      onKeyboardGrabReleased((reason) => {
        if (reason === 'escape') {
          pushToast(tab.id, 'keyboard_grab_released', 'info')
        }
      }),
    [pushToast, tab.id],
  )

  const copyFromRemote = () => {
    connection()?.requestClipboard()
  }

  const sendToRemote = () => {
    if (!localClipboardReadable()) {
      pushToast(tab.id, 'clipboard_unavailable', 'warn')
      return
    }
    readLocalClipboardRichText({ gesture: true })
      .then((read) => {
        const text = read.text
        if (text === '') {
          // An empty Android 10+ read is usually a permission/focus quirk on
          // the first try, not an empty clipboard. Say how to retry instead of
          // clearing the remote clipboard.
          if (nativeClipboardBridge() !== null) {
            pushToast(tab.id, 'clipboard_android_empty', 'warn')
            return
          }
        }
        // This click is a user gesture, so the browser may grant (or already
        // hold) the clipboard-read permission and hand over `text/html` too.
        const html = connection()?.clipboardHtmlCapable() === true
          ? read.html
          : ''
        connection()?.setClipboard(text, html)
      })
      .catch((error: unknown) => {
        const code = error instanceof Error ? error.message : ''
        if (nativeClipboardBridge() !== null && code === 'background') {
          pushToast(tab.id, 'clipboard_android_empty', 'warn')
          return
        }
        pushToast(tab.id, 'clipboard_read_failed', 'warn')
      })
  }

  // The desktop eats Win/Alt shortcuts before the page sees them, so these are
  // sent as ordinary key events straight from the toolbar. Nothing new goes on
  // the wire: the host already maps MetaLeft to VK_LWIN.
  const deliverKeyCombo = (combo: KeyCombo) => {
    // A toolbar click normally means this window owns the keyboard, but a
    // popout or a webview that lost focus can still report no focus. Ask the
    // window to take it back before the sequence leaves the page.
    if (!document.hasFocus()) window.focus()
    if (document.visibilityState !== 'visible') return
    for (const step of keySequence(combo.keys)) {
      connection()?.sendInput({ k: 'key', code: step.code, down: step.down })
    }
  }

  const comboForwardNeeded = () =>
    shouldAskComboForward({
      applicable: keyboardGrabApplicable() && keyboardGrabAvailable(),
      enabled: keyboardGrab,
      asked: comboForwardAsked,
      answeredThisSession: comboForwardAnswered,
    })

  const sendKeyCombo = (combo: KeyCombo) => {
    if (!tab.controlEnabled || !inputAvailable) return
    if (combo.confirmKey && !window.confirm(String(t(combo.confirmKey)))) {
      return
    }
    // First use of the combo menu asks once whether to enable forwarding.
    // The sequence itself is sent after the answer either way: declining only
    // means no keyboard grab.
    if (comboForwardNeeded()) {
      setComboPrompt({ combo, remember: true })
      return
    }
    deliverKeyCombo(combo)
  }

  const answerComboPrompt = (enable: boolean) => {
    const pending = comboPrompt
    if (!pending) return
    const answer = comboForwardAnswer(enable, pending.remember)
    setKeyboardGrabSetting(answer.enabled)
    if (answer.asked !== null) setComboForwardAsked(answer.asked)
    markComboForwardAnswered()
    setComboPrompt(null)
    if (pending.combo) deliverKeyCombo(pending.combo)
  }

  const comboMenu = inputAvailable ? (
    <ToolbarMenu
      icon={<Command size={13} />}
      label={t('session.comboKeys')}
      title={
        tab.controlEnabled
          ? t('session.comboKeys')
          : t('session.comboNeedsControl')
      }
      disabled={!tab.controlEnabled}
      footer={t('session.comboHint')}
      items={KEY_COMBOS.map((combo) => ({
        key: combo.id,
        label: `${combo.display} · ${t(combo.labelKey)}`,
        onSelect: () => sendKeyCombo(combo),
      }))}
    />
  ) : null

  const openPopout = () => {
    if (
      openSessionWindow({
        host: tab.host,
        port: tab.port,
        token: tab.token,
        label: tab.label,
        intent: tab.intent,
        deviceId: tab.deviceId,
        forceRelay: tab.forceRelay,
      })
    ) {
      closeTab(tab.id)
    }
  }

  const latency =
    tab.stats.latencyMs === null ? '—' : `${Math.round(tab.stats.latencyMs)} ms`
  const syntheticLabel = synthetic ? t('session.syntheticShort') : null
  const displays = tab.welcome?.displays ?? []
  // Live path from the local core's proxy first, then what the host's welcome
  // reported, then a legacy mapping (older cores mixed "relay"/"udp" into the
  // single transport field).
  const welcomeTransport = tab.welcome?.transport
  const livePath =
    tab.path ??
    (tab.transport === 'relay'
      ? 'relay'
      : tab.transport === 'p2p'
        ? 'p2p'
        : undefined)
  const legacyPath =
    welcomeTransport === 'relay'
      ? 'relay'
      : welcomeTransport === 'udp'
        ? 'p2p'
        : 'direct'
  const pathName = livePath ?? tab.welcome?.transport_path ?? legacyPath
  const pathLabel = PATH_LABELS[pathName] ?? pathName.toUpperCase()
  const protocolName =
    tab.protocol ??
    (welcomeTransport === 'relay' ? 'websocket' : welcomeTransport)
  const protocolLabel = protocolName
    ? (PROTOCOL_LABELS[protocolName] ?? protocolName.toUpperCase())
    : '—'
  // Follow the frame actually on screen; the welcome codec is only a snapshot
  // from connect time and goes stale when the preset changes.
  // The tile transport picks per frame whether zlib helps, so the wire codec
  // flips between `bgra` and `deflate-bgra`. The watermark shows the pixel
  // format instead: the compression choice is not something to read off it.
  const codecLabel = tab.frame
    ? codecName(tab.frame.codec).replace(/^deflate-/, '')
    : (tab.welcome?.tiles.codec ?? '')
  // The session transport names the HTTP leg directly: http2/http3 are the
  // RFC 8441/9220 WebSockets, websocket is the h1 baseline, and quic/tcp/udp
  // are raw MOLK streams without an HTTP version.
  const httpVersionLabel =
    protocolName === 'http2'
      ? 'HTTP/2'
      : protocolName === 'http3'
        ? 'HTTP/3'
        : protocolName === 'websocket'
          ? 'HTTP/1.1'
          : '—'
  // Follow the frame that is actually on screen: switching codecs (or a drop
  // back to tiles) shows up in the watermark on the next frame, not only when
  // the host restarts the stream.
  const frameCodec = tab.frame?.codec
  const encodingLabel =
    frameCodec === Codec.h264Stream
      ? 'H.264'
      : frameCodec === Codec.vp9Stream
        ? 'VP9'
        : frameCodec === Codec.vp8Stream
          ? 'VP8'
          : frameCodec === Codec.av1Stream
            ? 'AV1'
            : frameCodec === undefined && tab.streamCodec
              ? tab.streamCodec === 'h264'
                ? 'H.264'
                : tab.streamCodec.toUpperCase()
              : t('session.watermarkTiles')

  // Toasts carry protocol codes (`remote_clipboard_too_large`) as well as
  // host prose (`unknown key code: MetaLeft`). Code-shaped messages get a
  // translation lookup; anything with spaces is already user-facing text.
  const toastLabel = (message: string): string =>
    /^[a-z][a-z0-9_]*$/.test(message)
      ? String(t(`error.${message}`, { defaultValue: message }))
      : message

  return (
    <div
      ref={sessionRootRef}
      data-viewer-phase={tab.phase}
      data-viewer-activity={tab.viewerActivity ?? 'waiting'}
      className="relative flex min-h-0 flex-1 flex-col"
      onDragEnter={onSessionDragEnter}
      onDragOver={onSessionDragOver}
      onDragLeave={onSessionDragLeave}
      onDrop={onSessionDrop}
    >
      {dropActive ? (
        <div className="pointer-events-none absolute inset-0 z-[60] flex items-center justify-center bg-black/45 p-6 backdrop-blur-[2px]">
          <div className="flex max-w-[92vw] flex-col items-center gap-2 rounded-xl border-2 border-dashed border-accent/70 bg-surface/95 px-8 py-6 text-center shadow-2xl">
            <FolderOpen size={30} className="text-accent" />
            <span className="text-[13px] font-medium text-ink">
              {remoteDir !== ''
                ? t('files.dropToRemote', { path: remoteDir })
                : t('files.dropPickRemote')}
            </span>
          </div>
        </div>
      ) : null}
      {tab.error ? (
        <div
          className={
            (isFullscreen ? 'hidden' : 'flex flex-wrap items-center gap-2') +
            ' border-b border-danger/30 bg-danger/10 px-4 py-2 text-[12px] text-danger'
          }
        >
          <span className="min-w-0 flex-1">
            {needsCode
              ? t('session.badCode')
              : rateLimited
                ? t(
                    tab.errorCode === 'ip_banned'
                      ? 'error.ip_banned'
                      : 'error.too_many_attempts',
                  )
                : tab.errorCode === 'display_mode_busy'
                  ? t('session.displayModeBusy')
                  : displayModeError
                    ? t('session.displayModeFailed')
                    : tab.error
                      ? String(
                          t(`error.${tab.error}`, { defaultValue: tab.error }),
                        )
                      : ''}
          </span>
          {needsCode ? (
            <form
              className="flex items-center gap-1"
              onSubmit={(event) => {
                event.preventDefault()
                submitCode()
              }}
            >
              <input
                ref={retryInputRef}
                className="field h-7 w-32 px-2 font-mono text-[11px]"
                value={retryCode}
                onChange={(event) => setRetryCode(event.target.value)}
                placeholder={t('session.enterCode')}
                spellCheck={false}
                autoFocus
              />
              <button
                type="submit"
                className="btn h-7 px-2 text-[11px]"
                disabled={retryCode.trim() === ''}
              >
                {t('session.connect')}
              </button>
            </form>
          ) : null}
          {tab.error && !needsCode && !displayModeError && reconnectAvailable ? (
            <button
              type="button"
              onClick={reconnect}
              className="btn h-7 px-2 text-[11px]"
            >
              {t('session.reconnect')}
            </button>
          ) : null}
          {tab.error && !needsCode && !displayModeError && !reconnectAvailable ? (
            <button
              type="button"
              onClick={() => connection()?.dismissError()}
              className="btn h-7 px-2 text-[11px]"
            >
              {t('error.dismiss')}
            </button>
          ) : null}
          {displayModeError ? (
            <button
              type="button"
              onClick={() => connection()?.dismissError()}
              className="btn h-7 px-2 text-[11px]"
            >
              {t('error.dismiss')}
            </button>
          ) : null}
          {tab.error && !needsCode && /token|unauth|auth|invalid/i.test(tab.error) ? (
            <button
              type="button"
              onClick={requestAccessFromError}
              className="btn h-7 px-2 text-[11px]"
              title={t('home.requestAccessHint')}
            >
              {t('session.requestAccess')}
            </button>
          ) : null}
        </div>
      ) : null}

      {clipboardOffer !== null && !isFullscreen ? (
        <div className="flex flex-wrap items-center gap-2 border-b border-accent/30 bg-accent-soft/60 px-4 py-2 text-[12px] text-ink">
          <FolderOpen size={13} className="shrink-0 text-accent" />
          <div className="min-w-0 flex-1">
            <span className="break-words">
              {clipboardOffer.phase === 'failed'
                ? t('session.clipboardOfferFailed')
                : clipboardOffer.phase === 'downloading'
                  ? t('session.clipboardOfferProgress', {
                      received: formatOfferBytes(clipboardOffer.received),
                      total: formatOfferBytes(clipboardOffer.bytes),
                    })
                  : t('session.clipboardOffer', {
                      files: clipboardOffer.count,
                      size: formatOfferBytes(clipboardOffer.bytes),
                    })}
            </span>
            {clipboardOffer.note === 'virtual_unavailable' ? (
              <span className="mt-0.5 block text-[11px] text-muted">
                {t('session.clipboardOfferVirtualFallback')}
              </span>
            ) : null}
            {clipboardOffer.phase === 'downloading' ? (
              <div className="mt-1 h-1 w-full overflow-hidden rounded bg-line">
                <div
                  className="h-full bg-accent transition-[width]"
                  style={{ width: `${clipboardOfferPercent}%` }}
                />
              </div>
            ) : null}
          </div>
          {clipboardOffer.phase === 'downloading' ? (
            <button
              type="button"
              onClick={() => connection()?.cancelClipboardOffer()}
              className="btn h-7 px-2 text-[11px]"
            >
              {t('session.clipboardOfferCancel')}
            </button>
          ) : (
            <button
              type="button"
              onClick={() => connection()?.downloadClipboardOffer()}
              className="btn h-7 px-2 text-[11px]"
            >
              {t('session.clipboardOfferDownload')}
            </button>
          )}
          <button
            type="button"
            onClick={() => connection()?.dismissClipboardOffer()}
            className="btn h-7 px-2 text-[11px]"
            title={t('error.dismiss')}
          >
            <X size={12} />
          </button>
        </div>
      ) : null}

      <div
        className={
          isFullscreen
            ? 'flex min-h-0 flex-1'
            : 'flex min-h-0 flex-1 items-center justify-center p-3 sm:p-4'
        }
      >
        <div
          ref={surfaceRef}
          tabIndex={-1}
          onFocus={(event) => {
            setSurfaceFocused(true)
            if (grabEligible) setKeyboardGrab(true)
            // The canvas itself is not editable; with IME mode hand the
            // focus to the hidden input so the local IME can compose. A focus
            // event that bubbled up from the input already has the right
            // target and must not re-enter this branch.
            if (textInputEnabled && event.target === event.currentTarget) {
              keyboardRef.current?.focus({ preventScroll: true })
            }
          }}
          onBlur={(event) => {
            // Focus moving between the picture and its hidden IME input is
            // still the picture; only leaving it releases the keyboard.
            const next = event.relatedTarget as Node | null
            if (
              next !== null &&
              typeof next.nodeType === 'number' &&
              event.currentTarget.contains(next)
            ) {
              return
            }
            setSurfaceFocused(false)
            setKeyboardGrab(false)
          }}
          onPointerDown={onPointerDown}
          onPointerUp={onPointerUp}
          onPointerMove={onPointerMove}
          onMouseDown={(event) => onLockedMouseButton(event, true)}
          onMouseUp={(event) => onLockedMouseButton(event, false)}
          onPointerCancel={onPointerCancel}
          onLostPointerCapture={onLostPointerCapture}
          onPointerEnter={() => {
            pointerInSurface.current = true
            // Re-arm immediately instead of waiting for the shell's next poll.
            if (grabEligible) setKeyboardGrab(true)
          }}
          onPointerLeave={() => {
            // The shell releases the X11 grab for the same condition; stop
            // forwarding too, so those keys are local from this moment on.
            pointerInSurface.current = false
            panPointer.current = null
            watermarkProximity.onPointerLeave()
          }}
          // Files are dropped on the transfer panel's own drop zone, not on
          // the picture: a stray drop over the remote desktop must not start a
          // transfer, and a browser shell may not even deliver it.
          onContextMenu={(event) => {
            if (tab.controlEnabled) event.preventDefault()
          }}
          className={
            'relative h-full w-full touch-none select-none outline-none transition ' +
            (isFullscreen
              ? 'bg-canvas ' +
                (displayMode === 'actual'
                  ? 'overflow-auto'
                  : 'overflow-hidden')
              : 'rounded-xl border bg-black/70 ' +
                (displayMode === 'actual'
                  ? 'overflow-auto '
                  : 'flex items-center justify-center overflow-hidden ') +
                (tab.controlEnabled ? 'border-accent/45' : 'border-line'))
          }
        >
          {tab.frame ? (
            <div
              className={
                displayMode === 'actual'
                  ? 'relative'
                  : 'relative h-full w-full'
              }
              style={{
                ...(displayMode === 'actual'
                  ? {
                      width: tab.frame.screenW,
                      height: tab.frame.screenH,
                    }
                  : {}),
                ...(tab.phase === 'live' && !virtualMouse
                  ? // Only an explicit `false` means "the host sends no
                    // cursor": older cores omit the field and keep the
                    // previous behaviour.
                    welcome?.tiles.remote_cursor === false
                    ? {}
                    : welcome?.tiles.embedded_cursor
                      ? { cursor: 'none' }
                      : tab.controlEnabled
                        ? { cursor: remoteCursorCss ?? 'default' }
                        : {}
                  : {}),
              }}
            >
              <TileCanvas
                frame={tab.frame}
                mode={displayMode}
                sessionKey={tab.id}
              />
              {tab.lowFpsWatermark ? (
                <div
                  data-slow-frame-watermark="1"
                  className="pointer-events-none absolute bottom-3 left-3 z-10 rounded-md border border-warn/40 bg-black/55 px-2.5 py-1 text-[11px] text-white/85 backdrop-blur"
                >
                  {t('session.slowFrameWatermark')}
                </div>
              ) : null}
              {tab.phase === 'live' &&
              tab.viewerActivity === 'waiting' &&
              !tab.lowFpsWatermark ? (
                <div
                  data-viewer-waiting="1"
                  className="pointer-events-none absolute right-3 top-3 z-10 rounded-md border border-white/15 bg-black/55 px-2 py-1 text-[10px] text-white/75 backdrop-blur"
                >
                  {t('session.waitingFrame')}
                </div>
              ) : null}
              {(!tab.controlEnabled || virtualMouse || pointerLocked) &&
              !synthetic &&
              !welcome?.tiles.embedded_cursor ? (
                <RemoteCursor
                  shape={tab.cursorShape}
                  position={tab.cursorPosition}
                  welcome={welcome}
                  viewWidth={surfaceSize.width}
                  viewHeight={surfaceSize.height}
                  screenWidth={tab.frame?.screenW}
                  screenHeight={tab.frame?.screenH}
                  mode={displayMode}
                />
              ) : null}
              <div
                ref={watermarkBadgesRef}
                data-watermark="badges"
                className={
                  'pointer-events-none absolute left-3 top-3 flex flex-wrap gap-1.5 transition-opacity duration-200 ' +
                  (watermarkProximity.faded.badges
                    ? FADE_OPACITY_CLASS
                    : 'opacity-100')
                }
              >
                {qualityWatermark && welcome ? (
                  <span className="rounded-md border border-white/15 bg-black/65 px-2 py-1 font-mono text-[10px] text-white/85 backdrop-blur">
                    {welcome.tiles.screen_w}×{welcome.tiles.screen_h}
                  </span>
                ) : null}
                {qualityWatermark && welcome ? (
                  <span className="rounded-md border border-white/15 bg-black/65 px-2 py-1 font-mono text-[10px] uppercase text-white/85 backdrop-blur">
                    {codecLabel}
                  </span>
                ) : null}
                {qualityWatermark && welcome ? (
                  <span className="rounded-md border border-accent/40 bg-black/65 px-2 py-1 font-mono text-[10px] text-accent backdrop-blur">
                    {encodingLabel}
                  </span>
                ) : null}
                {qualityWatermark && welcome ? (
                  <span className="rounded-md border border-white/15 bg-black/65 px-2 py-1 font-mono text-[10px] text-white/85 backdrop-blur">
                    {t('session.watermarkLink')} {pathLabel} · {protocolLabel} ·{' '}
                    {httpVersionLabel}
                  </span>
                ) : null}
                {qualityWatermark && welcome?.tiles.backend ? (
                  <span className="rounded-md border border-white/15 bg-black/65 px-2 py-1 font-mono text-[10px] text-white/85 backdrop-blur">
                    {welcome.tiles.backend}
                    {welcome.version ? ` · v${welcome.version}` : ''}
                  </span>
                ) : null}
                {syntheticLabel ? (
                  <span className="rounded-md border border-warn/40 bg-warn/10 px-2 py-1 font-mono text-[10px] text-warn backdrop-blur">
                    {syntheticLabel}
                  </span>
                ) : null}
                {tab.controlEnabled && inputAvailable ? (
                  <span className="rounded-md border border-accent/50 bg-accent-soft px-2 py-1 font-mono text-[10px] text-accent backdrop-blur">
                    {t('session.controlOn')}
                  </span>
                ) : null}
                {hostCaptureStalled(tab.hostCaptureState) ? (
                  // The host says a viewer is waiting but its screen reads
                  // stopped: the picture will not change again. Placed with
                  // the badges that do not depend on the quality watermark, so
                  // a frozen session explains itself even with it switched off.
                  <span
                    data-capture-state="stalled"
                    className="rounded-md border border-warn/50 bg-black/70 px-2 py-1 font-mono text-[10px] text-warn backdrop-blur"
                  >
                    {t('session.captureStalled')}
                  </span>
                ) : null}
              </div>

              {qualityWatermark ? (
                <div
                  ref={watermarkStatsRef}
                  data-watermark="stats"
                  className={
                    'pointer-events-none absolute bottom-3 right-3 flex items-center gap-2 rounded-md border border-white/15 bg-black/65 px-2.5 py-1 font-mono text-[10px] text-white/80 backdrop-blur transition-opacity duration-200 ' +
                    (watermarkProximity.faded.stats
                      ? FADE_OPACITY_CLASS
                      : 'opacity-100')
                  }
                >
                  <span className="text-accent">{tab.stats.fps} fps</span>
                  <span>{latency}</span>
                  <span>{formatBandwidth(tab.stats.bytesPerSec)}</span>
                  <span className="text-accent">{encodingLabel}</span>
                  {tab.phase === 'live' && tab.viewerActivity === 'waiting' ? (
                    <span data-stats-waiting="1" className="text-warn">
                      {t('session.waitingFrame')}
                    </span>
                  ) : null}
                  <span className="text-muted/60">
                    {pathLabel}/{protocolLabel}/{httpVersionLabel}
                  </span>
                </div>
              ) : null}
            </div>
          ) : (
            <div className="pointer-events-none absolute inset-0 flex items-center justify-center">
              <div
                ref={watermarkConnectingRef}
                data-watermark="connecting"
                className={
                  'flex items-center justify-center gap-2 text-sm text-muted transition-opacity duration-200 ' +
                  (watermarkProximity.faded.connecting
                    ? FADE_OPACITY_CLASS
                    : 'opacity-100')
                }
              >
                <Radio size={15} className="animate-pulse text-accent" />
                {tab.phase === 'connecting'
                  ? tab.notice === 'waiting_approval'
                    ? (
                      <span className="flex flex-col items-center gap-2">
                        <span className="flex items-center gap-2">
                          <Radio
                            size={15}
                            className="animate-pulse text-accent"
                          />
                          {t('session.waitingApproval')}
                          {approvalLeft !== null
                            ? ` · ${approvalLeft}s`
                            : ''}
                        </span>
                        <button
                          type="button"
                          onClick={cancelApproval}
                          className="pointer-events-auto btn h-7 px-2 text-[11px]"
                        >
                          <X size={12} />
                          {t('session.cancelRequest')}
                        </button>
                      </span>
                    )
                    : (
                      <span className="flex flex-col items-center gap-2">
                        <span className="flex items-center gap-2">
                          {tab.relayJoining
                            ? t('session.establishingRelay')
                            : t('session.connecting')}
                        </span>
                        {showCancel ? (
                          <button
                            type="button"
                            onClick={abandonConnect}
                            className="pointer-events-auto btn h-7 px-2 text-[11px]"
                          >
                            <X size={12} />
                            {t('home.cancelConnect')}
                          </button>
                        ) : null}
                      </span>
                    )
                  : t('session.waiting')}
              </div>
            </div>
          )}

          {tab.phase === 'disconnected' ? (
            <div
              data-disconnect-reason={tab.disconnectReason ?? ''}
              className="absolute inset-0 z-20 flex flex-col items-center justify-center gap-2 rounded-xl bg-black/65 px-4 text-center"
            >
              <div className="text-base font-semibold text-ink">
                {t('session.disconnected')}
              </div>
              {tab.disconnectReason ? (
                <div
                  data-disconnect-reason-label="1"
                  className="text-[12px] text-warn"
                >
                  {t(`session.disconnectReason.${tab.disconnectReason}`)}
                </div>
              ) : null}
              {tab.disconnectDetail ? (
                <div
                  data-disconnect-detail="1"
                  className="max-w-[80vw] break-words text-[11px] text-muted"
                >
                  {tab.disconnectDetail}
                </div>
              ) : null}
              {retryLeft !== null ? (
                <div className="text-[12px] text-muted">
                  {t('session.retryIn', { seconds: retryLeft })}
                </div>
              ) : null}
              <div className="mt-1 flex gap-2">
                <button
                  type="button"
                  className="btn btn-primary h-8"
                  onClick={() => connection()?.reconnectNow()}
                >
                  {t('session.retryNow')}
                </button>
                <button
                  type="button"
                  className="btn h-8"
                  onClick={() => {
                    connection()?.disconnect()
                    closeTab(tab.id)
                  }}
                >
                  {t('session.stopRetry')}
                </button>
              </div>
            </div>
          ) : null}

          {quickOpen ? (
            <div
              ref={quickBarRef}
              className="pointer-events-auto absolute left-1/2 top-3 z-40 flex w-max max-w-[96vw] -translate-x-1/2 items-center gap-0.5 overflow-x-auto rounded-full border border-line bg-surface/95 px-1.5 py-1 text-ink shadow-lg backdrop-blur"
              onPointerDown={(event) => event.stopPropagation()}
              onPointerUp={(event) => event.stopPropagation()}
              onBlur={(event) => {
                if (barPinned) return
                const next = event.relatedTarget as Element | null
                if (next?.closest?.('[data-toolbar-menu]')) return
                if (!event.currentTarget.contains(next as Node | null)) {
                  setQuickOpen(false)
                }
              }}
            >
              <button
                type="button"
                onClick={() => {
                  const next = !barPinned
                  setBarPinned(next)
                  // Pinning keeps the expanded toolbar on screen.
                  if (next) setQuickOpen(true)
                  try {
                    window.localStorage.setItem(
                      'molink.toolbarPinned',
                      next ? '1' : '0',
                    )
                  } catch {
                    // The pin still works for this session.
                  }
                }}
                className={
                  'btn h-7 w-7 shrink-0 !px-0 ' +
                  (barPinned ? 'text-accent' : 'btn-quiet')
                }
                title={
                  barPinned ? t('session.unpinToolbar') : t('session.pinToolbar')
                }
                aria-label={
                  barPinned ? t('session.unpinToolbar') : t('session.pinToolbar')
                }
                aria-pressed={barPinned}
              >
                {barPinned ? <PinOff size={13} /> : <Pin size={13} />}
              </button>
              <button
                type="button"
                onClick={() => {
                  setBarPinned(false)
                  try {
                    window.localStorage.setItem('molink.toolbarPinned', '0')
                  } catch {
                    // Ignore: closing matters more than remembering it.
                  }
                  setQuickOpen(false)
                }}
                className="btn btn-quiet h-7 w-7 shrink-0 !px-0"
                title={t('session.quickActions')}
                aria-label={t('session.quickActions')}
              >
                <X size={14} />
              </button>
              {isFullscreen ? (
                <span
                  className="chip max-w-[8rem] shrink-0 truncate !px-1.5 !py-0 text-[10px]"
                  title={tab.label}
                >
                  {tab.label}
                </span>
              ) : null}
              <button
                type="button"
                onClick={toggleFullscreen}
                className="btn btn-quiet h-7 w-7 shrink-0 !px-0"
                title={
                  isFullscreen
                    ? t('session.exitFullscreen')
                    : t('session.fullscreen')
                }
                aria-label={
                  isFullscreen
                    ? t('session.exitFullscreen')
                    : t('session.fullscreen')
                }
              >
                {isFullscreen ? (
                  <Minimize2 size={14} />
                ) : (
                  <Maximize2 size={14} />
                )}
              </button>
              {/* The session's own entries live at the head of the bar, in
                  front of the picture controls. A compact bar can still
                  overflow (the quality controls alone fill a phone-width
                  bar), and anything placed after them would be clipped
                  off-screen with no visible scroll affordance. */}
              {compactBar ? (
                <ToolbarMenu
                  icon={<Wrench size={13} />}
                  label={t('session.tools')}
                  title={t('session.tools')}
                  items={[
                    ...sessionEntries.map((entry) => ({
                      key: entry.key,
                      label: entry.label,
                      icon:
                        entry.key === 'chat' ? (
                          <MessageSquare size={12} />
                        ) : entry.key === 'files' ? (
                          <FolderOpen size={12} />
                        ) : (
                          <TerminalIcon size={12} />
                        ),
                      active:
                        entry.key === 'chat'
                          ? chatOpen
                          : entry.key === 'files'
                            ? filesOpen
                            : terminalOpen,
                      onSelect: () => {
                        if (entry.key === 'chat') setChatUnread(0)
                        openPane(tab.id, entry.key)
                      },
                    })),
                    ...(callAvailable
                      ? [
                          {
                            key: 'call',
                            label:
                              callPhase === 'idle'
                                ? t('call.start')
                                : t('call.hangup'),
                            icon:
                              callPhase === 'idle' ? (
                                <Phone size={12} />
                              ) : (
                                <PhoneOff size={12} />
                              ),
                            active: callPhase !== 'idle',
                            onSelect:
                              callPhase === 'idle'
                                ? startVoiceCall
                                : hangupVoiceCall,
                          },
                        ]
                      : []),
                    ...(inputAvailable
                      ? [
                          {
                            key: 'control',
                            label: tab.controlEnabled
                              ? t('session.stopControl')
                              : t('session.startControl'),
                            icon: tab.controlEnabled ? (
                              <Hand size={12} />
                            ) : (
                              <MousePointer2 size={12} />
                            ),
                            active: tab.controlEnabled,
                            onSelect: () => {
                              const next = !tab.controlEnabled
                              setControlEnabled(tab.id, next)
                              if (!next) setVirtualMouse(false)
                            },
                          },
                          {
                            key: 'sas',
                            label: t('session.ctrlAltDel'),
                            icon: <Keyboard size={12} />,
                            onSelect: () => connection()?.sendInput({ k: 'sas' }),
                          },
                          ...(relativeCapable
                            ? [
                                {
                                  key: 'pointer-lock',
                                  label: pointerLocked
                                    ? t('session.pointerLockOff')
                                    : t('session.pointerLock'),
                                  icon: <Crosshair size={12} />,
                                  active: pointerLocked,
                                  onSelect: togglePointerLock,
                                },
                              ]
                            : []),
                        ]
                      : []),
                    ...(!popout && localMode
                      ? [
                          {
                            key: 'popout',
                            label: t('session.popOut'),
                            icon: <ExternalLink size={12} />,
                            onSelect: openPopout,
                          },
                        ]
                      : []),
                  ]}
                />
              ) : (
                <>
                  {sessionEntries.map((entry) =>
                    entry.key === 'chat' ? (
                      <button
                        key={entry.key}
                        type="button"
                        onClick={() => {
                          setChatUnread(0)
                          openPane(tab.id, 'chat')
                        }}
                        className={
                          'relative btn h-7 w-7 shrink-0 !px-0 ' +
                          (chatOpen ? 'text-accent' : 'btn-quiet')
                        }
                        title={entry.label}
                        aria-label={entry.label}
                      >
                        <MessageSquare size={13} />
                        {chatUnread > 0 && !chatOpen ? (
                          <span className="absolute -right-0.5 -top-0.5 grid h-4 min-w-4 place-items-center rounded-full bg-danger px-1 text-[9px] font-semibold text-white">
                            {chatUnread > 9 ? '9+' : chatUnread}
                          </span>
                        ) : null}
                      </button>
                    ) : entry.key === 'files' ? (
                      <button
                        key={entry.key}
                        type="button"
                        onClick={() => openPane(tab.id, 'files')}
                        className={
                          'btn h-7 w-7 shrink-0 !px-0 ' +
                          (filesOpen ? 'text-accent' : 'btn-quiet')
                        }
                        title={entry.label}
                        aria-label={entry.label}
                      >
                        <FolderOpen size={13} />
                      </button>
                    ) : (
                      <button
                        key={entry.key}
                        type="button"
                        onClick={() => openPane(tab.id, 'terminal')}
                        className={
                          'btn h-7 w-7 shrink-0 !px-0 ' +
                          (terminalOpen ? 'text-accent' : 'btn-quiet')
                        }
                        title={entry.label}
                        aria-label={entry.label}
                      >
                        <TerminalIcon size={13} />
                      </button>
                    ),
                  )}
                  {callAvailable ? (
                    <button
                      type="button"
                      onClick={
                        callPhase === 'idle'
                          ? startVoiceCall
                          : hangupVoiceCall
                      }
                      className={
                        'btn h-7 w-7 shrink-0 !px-0 ' +
                        (callPhase === 'idle'
                          ? 'btn-quiet'
                          : 'border-accent/50 bg-accent-soft text-accent')
                      }
                      title={
                        callPhase === 'idle' ? t('call.start') : t('call.hangup')
                      }
                      aria-label={
                        callPhase === 'idle' ? t('call.start') : t('call.hangup')
                      }
                      aria-pressed={callPhase !== 'idle'}
                    >
                      {callPhase === 'idle' ? (
                        <Phone size={13} />
                      ) : (
                        <PhoneOff size={13} />
                      )}
                    </button>
                  ) : null}
                  {inputAvailable ? (
                    <>
                      <button
                        type="button"
                        onClick={() => {
                          const next = !tab.controlEnabled
                          setControlEnabled(tab.id, next)
                          if (!next) setVirtualMouse(false)
                        }}
                        className={
                          'btn h-7 w-7 shrink-0 !px-0 ' +
                          (tab.controlEnabled
                            ? 'border-accent/50 bg-accent-soft text-accent'
                            : 'btn-quiet')
                        }
                        title={
                          tab.controlEnabled
                            ? t('session.stopControl')
                            : t('session.startControl')
                        }
                        aria-label={
                          tab.controlEnabled
                            ? t('session.stopControl')
                            : t('session.startControl')
                        }
                        aria-pressed={tab.controlEnabled}
                      >
                        {tab.controlEnabled ? (
                          <Hand size={13} />
                        ) : (
                          <MousePointer2 size={13} />
                        )}
                      </button>
                      <button
                        type="button"
                        onClick={() => connection()?.sendInput({ k: 'sas' })}
                        className="btn btn-quiet h-7 w-7 shrink-0 !px-0"
                        title={t('session.ctrlAltDelHint')}
                        aria-label={t('session.ctrlAltDel')}
                      >
                        <Keyboard size={13} />
                      </button>
                      {relativeCapable ? (
                        <button
                          type="button"
                          onClick={togglePointerLock}
                          className={
                            'btn h-7 w-7 shrink-0 !px-0 ' +
                            (pointerLocked
                              ? 'border-accent/50 bg-accent-soft text-accent'
                              : 'btn-quiet')
                          }
                          title={
                            pointerLocked
                              ? t('session.pointerLockOff')
                              : t('session.pointerLock')
                          }
                          aria-label={
                            pointerLocked
                              ? t('session.pointerLockOff')
                              : t('session.pointerLock')
                          }
                          aria-pressed={pointerLocked}
                        >
                          <Crosshair size={13} />
                        </button>
                      ) : null}
                      {comboMenu}
                    </>
                  ) : null}
                  {!popout && localMode ? (
                    <button
                      type="button"
                      onClick={openPopout}
                      className="btn btn-quiet h-7 w-7 shrink-0 !px-0"
                      title={t('session.popOut')}
                      aria-label={t('session.popOut')}
                    >
                      <ExternalLink size={13} />
                    </button>
                  ) : null}
                </>
              )}
              {compactBar ? comboMenu : null}
              <span className="mx-0.5 h-4 w-px shrink-0 bg-line" />
              {(['fit', 'actual', 'fill'] as DisplayMode[]).map((mode) => (
                <button
                  key={mode}
                  type="button"
                  onClick={() => changeDisplayMode(mode)}
                  className={
                    'btn h-7 shrink-0 px-2 text-[11px] ' +
                    (displayMode === mode ? 'btn-primary' : 'btn-quiet')
                  }
                >
                  {t(`session.${mode}`)}
                </button>
              ))}
              <QualityPanel
                preset={presetId}
                applied={tab.appliedPreset}
                codecPreference={codecPreference}
                advanced={advancedQuality}
                advancedParams={advancedParams}
                codecOptions={codecOptions}
                codecsRefused={codecsRefused}
                onAdvancedChange={(patch) => setTabAdvanced(tab.id, patch)}
                onBackToPreset={() => {
                  // Return to the tier that was selected before advanced mode
                  // and restart at its own resting rate, not the custom one.
                  const tier =
                    presetId === 'auto' ? autoTier : presetPlan(presetId).mode
                  const plan = presetFpsPlan(presetId, tier)
                  fpsState.current = {
                    target: plan.start,
                    good: 0,
                    bad: 0,
                    lastChange: performance.now(),
                  }
                  setTargetFps(plan.start)
                  setAdvancedQuality(false)
                }}
                onOpenChange={setQualityPanelOpen}
                onPreset={(next) => {
                  setTabPreset(tab.id, next)
                  // A new tier starts at its own resting rate instead of
                  // inheriting the previous tier's adapted one.
                  const tier =
                    next === 'auto' ? autoTier : presetPlan(next).mode
                  const plan = presetFpsPlan(next, tier)
                  fpsState.current = {
                    target: plan.start,
                    good: 0,
                    bad: 0,
                    lastChange: performance.now(),
                  }
                  setTargetFps(plan.start)
                  if (next === 'auto') setAutoTier('balanced')
                }}
              />
              {codecOptions.length > 0 ? (
                <label
                  className="flex shrink-0 items-center gap-1 rounded-md border border-line bg-panel px-1.5 text-muted"
                  title={t('session.codec')}
                >
                  <Cpu size={12} />
                  <select
                    value={codecPreference}
                    onChange={(event) => {
                      const value = event.target.value
                      // truecolour asks for 4:4:4 and the tile path; every
                      // video encoder here is 4:2:0. Warn that choosing one
                      // exits truecolour, then leave the tier so the UI and
                      // the picture agree.
                      if (codecExitsTruecolor(presetId, value)) {
                        if (!window.confirm(
                          String(t('session.codecExitsTruecolor')),
                        )) {
                          return
                        }
                        setTabPreset(tab.id, 'auto')
                      }
                      connection()?.setStreamCodec(value)
                    }}
                    aria-label={t('session.codec')}
                    className="h-7 bg-transparent text-[11px] text-ink outline-none [&>option]:bg-surface [&>option]:text-ink"
                  >
                    <option value="auto">{t('session.codecAuto')}</option>
                    {codecOptions.map((codec) => (
                      <option key={codec} value={codec}>
                        {codec === 'tiles'
                          ? t('session.codecTiles')
                          : codec === 'h264'
                            ? 'H.264'
                            : codec.toUpperCase()}
                      </option>
                    ))}
                  </select>
                  {codecUnavailable ? (
                    <span
                      className="shrink-0 text-[10px] text-danger"
                      title={t('session.codecUnavailable')}
                    >
                      {t('session.codecUnavailableShort')}
                    </span>
                  ) : null}
                </label>
              ) : null}
              <button
                type="button"
                onClick={() => setQualityWatermark(!qualityWatermark)}
                className={
                  'btn h-7 w-7 shrink-0 !px-0 ' +
                  (qualityWatermark ? 'btn-primary' : 'btn-quiet')
                }
                title={t('settings.watermark')}
                aria-label={t('settings.watermark')}
                aria-pressed={qualityWatermark}
              >
                <Activity size={13} />
              </button>
              {displays.length > 1 ? (
                <label
                  className="flex shrink-0 items-center gap-1 rounded-md border border-line bg-panel px-1.5 text-muted"
                  title={t('session.display')}
                >
                  <Monitor size={12} />
                  <select
                    value={tab.displayIndex}
                    onChange={(event) =>
                      connection()?.setDisplay(Number(event.target.value))
                    }
                    aria-label={t('session.display')}
                    className="h-7 max-w-[8rem] bg-transparent text-[11px] text-ink outline-none [&>option]:bg-surface [&>option]:text-ink"
                  >
                    {displays.map((display) => (
                      <option key={display.index} value={display.index}>
                        {display.name || `Display ${display.index + 1}`}
                      </option>
                    ))}
                  </select>
                </label>
              ) : null}
              {welcome && !welcome.tiles.synthetic &&
              welcome.tiles.can_set_display_mode !== false ? (
                <label
                  className="flex shrink-0 items-center gap-1 rounded-md border border-line bg-panel px-1.5 text-muted"
                  title={t('session.resolution')}
                >
                  <Monitor size={12} />
                  <select
                    value={`${tab.frame?.screenW ?? welcome.tiles.screen_w}x${
                      tab.frame?.screenH ?? welcome.tiles.screen_h
                    }`}
                    onChange={(event) => {
                      const [width, height] = event.target.value
                        .split('x')
                        .map(Number)
                      if (width && height) {
                        connection()?.setDisplayMode(width, height)
                      }
                    }}
                    aria-label={t('session.resolution')}
                    className="h-7 bg-transparent text-[11px] text-ink outline-none [&>option]:bg-surface [&>option]:text-ink"
                  >
                    {[
                      `${tab.frame?.screenW ?? welcome.tiles.screen_w}x${
                        tab.frame?.screenH ?? welcome.tiles.screen_h
                      }`,
                      '1280x720',
                      '1920x1080',
                      '2560x1440',
                      '3840x2160',
                    ]
                      .filter((value, index, all) => all.indexOf(value) === index)
                      .map((value) => (
                        <option key={value} value={value}>
                          {value}
                        </option>
                      ))}
                  </select>
                </label>
              ) : null}
              <span className="mx-0.5 h-4 w-px shrink-0 bg-line" />
              {clipboardAvailable && !compactBar ? (
                <>
                  <button
                    type="button"
                    onClick={() =>
                      setClipboardEnabled(tab.id, !tab.clipboardEnabled)
                    }
                    className={
                      'btn h-7 w-7 shrink-0 !px-0 ' +
                      (tab.clipboardEnabled ? 'text-accent' : 'btn-quiet')
                    }
                    title={
                      tab.clipboardEnabled
                        ? t('session.clipboardOff')
                        : t('session.clipboardOn')
                    }
                    aria-label={
                      tab.clipboardEnabled
                        ? t('session.clipboardOff')
                        : t('session.clipboardOn')
                    }
                    aria-pressed={tab.clipboardEnabled}
                  >
                    {tab.clipboardEnabled ? (
                      <ClipboardCheck size={13} />
                    ) : (
                      <ClipboardX size={13} />
                    )}
                  </button>
                  <button
                    type="button"
                    onClick={copyFromRemote}
                    disabled={!tab.clipboardEnabled}
                    className="btn btn-quiet h-7 w-7 shrink-0 !px-0"
                    title={t('session.clipboardGet')}
                    aria-label={t('session.clipboardGet')}
                  >
                    <ClipboardCopy size={13} />
                  </button>
                  <button
                    type="button"
                    onClick={sendToRemote}
                    disabled={!tab.clipboardEnabled}
                    className="btn btn-quiet h-7 w-7 shrink-0 !px-0"
                    title={t('session.clipboardSet')}
                    aria-label={t('session.clipboardSet')}
                  >
                    <ClipboardPaste size={13} />
                  </button>
                </>
              ) : null}
              {clipboardAvailable && compactBar ? (
                <ToolbarMenu
                  icon={
                    tab.clipboardEnabled ? (
                      <ClipboardCheck size={13} />
                    ) : (
                      <ClipboardX size={13} />
                    )
                  }
                  label={t('session.clipboard')}
                  title={t('session.clipboard')}
                  items={[
                    {
                      key: 'toggle',
                      label: tab.clipboardEnabled
                        ? t('session.clipboardOff')
                        : t('session.clipboardOn'),
                      icon: tab.clipboardEnabled ? (
                        <ClipboardCheck size={12} />
                      ) : (
                        <ClipboardX size={12} />
                      ),
                      active: tab.clipboardEnabled,
                      onSelect: () =>
                        setClipboardEnabled(tab.id, !tab.clipboardEnabled),
                    },
                    {
                      key: 'get',
                      label: t('session.clipboardGet'),
                      icon: <ClipboardCopy size={12} />,
                      disabled: !tab.clipboardEnabled,
                      onSelect: copyFromRemote,
                    },
                    {
                      key: 'set',
                      label: t('session.clipboardSet'),
                      icon: <ClipboardPaste size={12} />,
                      disabled: !tab.clipboardEnabled,
                      onSelect: sendToRemote,
                    },
                  ]}
                />
              ) : null}
              {audioAvailable ? (
                <button
                  type="button"
                  onClick={toggleAudio}
                  className={
                    'btn h-7 w-7 shrink-0 !px-0 ' +
                    (audioOn ? 'text-accent' : 'btn-quiet')
                  }
                  title={audioToggleLabel}
                  aria-label={audioToggleLabel}
                  aria-pressed={audioOn}
                >
                  {audioOn ? <Volume2 size={13} /> : <VolumeX size={13} />}
                </button>
              ) : audioUnavailableNote !== '' ? (
                <button
                  type="button"
                  disabled
                  className="btn btn-quiet h-7 w-7 shrink-0 cursor-not-allowed !px-0 opacity-60"
                  title={`${t('session.audioUnavailable')}: ${audioUnavailableNote}`}
                  aria-label={`${t('session.audioUnavailable')}: ${audioUnavailableNote}`}
                >
                  <VolumeX size={13} />
                </button>
              ) : null}
              {audioAvailable && audioOn ? (
                <input
                  type="range"
                  min={0}
                  max={1}
                  step={0.05}
                  value={audioVolume}
                  onChange={(event) =>
                    changeAudioVolume(Number(event.target.value))
                  }
                  className="h-1 w-14 shrink-0 cursor-pointer"
                  style={{ accentColor: 'var(--accent)' }}
                  aria-label={t('session.audioVolume')}
                />
              ) : null}
              <span className="mx-0.5 h-4 w-px shrink-0 bg-line" />
              {compactBar ? (
                <ToolbarMenu
                  icon={theme === 'dark' ? <Sun size={13} /> : <Moon size={13} />}
                  label={t('session.appearance')}
                  title={t('session.appearance')}
                  items={[
                    {
                      key: 'theme',
                      label:
                        theme === 'dark'
                          ? t('settings.themeLight')
                          : t('settings.themeDark'),
                      icon: theme === 'dark' ? <Sun size={12} /> : <Moon size={12} />,
                      onSelect: toggleTheme,
                    },
                    {
                      key: 'settings',
                      label: t('settings.title'),
                      icon: <Settings2 size={12} />,
                      onSelect: () => setSettingsOpen(true),
                    },
                  ]}
                />
              ) : (
                <>
                  <button
                    type="button"
                    onClick={toggleTheme}
                    className="btn btn-quiet h-7 w-7 shrink-0 !px-0"
                    title={theme === 'dark' ? t('settings.themeLight') : t('settings.themeDark')}
                    aria-label={theme === 'dark' ? t('settings.themeLight') : t('settings.themeDark')}
                  >
                    {theme === 'dark' ? <Sun size={13} /> : <Moon size={13} />}
                  </button>
                  <button
                    type="button"
                    onClick={() => setSettingsOpen(true)}
                    className="btn btn-quiet h-7 w-7 shrink-0 !px-0"
                    title={t('settings.title')}
                    aria-label={t('settings.title')}
                  >
                    <Settings2 size={13} />
                  </button>
                </>
              )}
              <span className="mx-0.5 h-4 w-px shrink-0 bg-line" />
              {compactBar ? (
                <span
                  className="chip !px-1.5 !py-0 text-[10px]"
                  title={`${t('session.path')}: ${pathLabel} · ${t('session.protocol')}: ${protocolLabel}`}
                >
                  {pathLabel}·{protocolLabel}
                </span>
              ) : (
                <>
                  <span className="chip !px-1.5 !py-0 text-[10px]" title={t('session.path')}>
                    {pathLabel}
                  </span>
                  <span className="chip !px-1.5 !py-0 text-[10px]" title={t('session.protocol')}>
                    {protocolLabel}
                  </span>
                </>
              )}
              {tab.av1Active ? (
                <span
                  className="chip !px-1.5 !py-0 text-[10px] text-emerald-500"
                  title={`AV1 ${tab.av1WireBytes ?? 0} B wire → ${tab.av1DecodedBytes ?? 0} B decoded`}
                >
                  AV1
                </span>
              ) : null}
              {isFullscreen && tab.welcome?.security ? (
                <span
                  className={
                    'chip flex items-center gap-1 !px-1.5 !py-0 text-[10px] ' +
                    (tab.welcome.security === 'e2e'
                      ? 'text-sky-500'
                      : tab.welcome.security === 'relay'
                        ? 'text-amber-500'
                        : 'text-warn')
                  }
                  title={
                    tab.welcome.security === 'e2e'
                      ? t('session.secureE2e')
                      : tab.welcome.security === 'relay'
                        ? t('session.secureRelay')
                        : t('session.insecureHint')
                  }
                >
                  {tab.welcome.security === 'none' ? (
                    <ShieldOff size={11} />
                  ) : (
                    <ShieldCheck size={11} />
                  )}
                  {tab.welcome.security === 'e2e'
                    ? t('session.secureE2eShort')
                    : tab.welcome.security === 'relay'
                      ? t('session.secureRelayShort')
                      : t('session.insecureShort')}
                </span>
              ) : null}
              <span className="mx-0.5 h-4 w-px shrink-0 bg-line" />
              <button
                type="button"
                onClick={() => {
                  if (popout) {
                    if (shellInfo.enabled) windowAction('close')
                    else window.close()
                  } else {
                    closeTab(tab.id)
                  }
                }}
                className="btn btn-quiet h-7 w-7 shrink-0 !px-0 hover:!border-danger/50 hover:!text-danger"
                title={popout ? t('session.closeWindow') : t('session.disconnect')}
                aria-label={popout ? t('session.closeWindow') : t('session.disconnect')}
              >
                {popout ? <X size={14} /> : <LogOut size={13} />}
              </button>
            </div>
          ) : (
            <button
              type="button"
              onPointerDown={quickHandleDown}
              onPointerMove={quickHandleMove}
              onPointerUp={quickHandleUp}
              onPointerCancel={quickHandleUp}
              onClick={toggleQuickOpen}
              className="pointer-events-auto absolute z-40 grid h-10 w-10 cursor-move touch-none place-items-center rounded-full border border-line bg-surface/90 text-muted shadow-lg backdrop-blur hover:text-ink"
              style={{ left: quickHandlePos.x, top: quickHandlePos.y }}
              title={t('session.quickActions')}
              aria-label={t('session.quickActions')}
            >
              <Settings2 size={15} />
              {chatUnread > 0 && !chatOpen ? (
                <span className="absolute -right-0.5 -top-0.5 h-2.5 w-2.5 rounded-full bg-danger ring-2 ring-surface" />
              ) : null}
            </button>
          )}

          {callPhase !== 'idle' ? (
            <div
              ref={callBarRef}
              data-local-input="true"
              style={{ left: callBarPos.x, top: callBarPos.y }}
              className="pointer-events-auto absolute z-30 flex max-w-[calc(100%-1.5rem)] items-center gap-2 rounded-full border border-line bg-surface/95 px-2 py-1.5 text-[11px] shadow-lg backdrop-blur"
              onPointerDown={(event) => event.stopPropagation()}
              onPointerUp={(event) => event.stopPropagation()}
            >
              <button
                type="button"
                onPointerDown={callHandleDown}
                onPointerMove={callHandleMove}
                onPointerUp={callHandleUp}
                onPointerCancel={callHandleUp}
                className="grid h-6 w-4 shrink-0 cursor-move touch-none place-items-center rounded-full text-muted transition hover:bg-panel hover:text-ink"
                title={t('session.moveCallBar')}
                aria-label={t('session.moveCallBar')}
              >
                <GripHorizontal size={12} />
              </button>
              <span
                className={
                  callPhase === 'active' ? 'text-accent' : 'text-warn'
                }
              >
                {callPhase === 'active' ? (
                  <Phone size={13} />
                ) : (
                  <PhoneOff size={13} />
                )}
              </span>
              <span className="whitespace-nowrap">
                {callPhase === 'ringing'
                  ? t('call.calling')
                  : `${t('call.inCall')} ${formatCallTime(callSeconds)}`}
              </span>
              {callPhase === 'active' ? (
                <button
                  type="button"
                  onClick={toggleCallMute}
                  className={
                    'grid h-6 w-6 place-items-center rounded-full transition hover:bg-panel ' +
                    (callMuted ? 'text-danger' : 'text-muted hover:text-ink')
                  }
                  title={callMuted ? t('call.unmute') : t('call.mute')}
                  aria-label={callMuted ? t('call.unmute') : t('call.mute')}
                >
                  {callMuted ? <MicOff size={13} /> : <Mic size={13} />}
                </button>
              ) : null}
              {callNotice ? (
                <span className="whitespace-nowrap text-warn">
                  {t(`call.${callNotice}`)}
                </span>
              ) : null}
              {hostMic === false && callPhase === 'active' ? (
                <span className="hidden whitespace-nowrap text-warn sm:inline">
                  {t('call.hostNoMic')}
                </span>
              ) : null}
              <button
                type="button"
                onClick={hangupVoiceCall}
                className="flex items-center gap-1 rounded-full bg-danger/15 px-2 py-1 text-danger transition hover:bg-danger/25"
                title={t('call.hangup')}
              >
                <PhoneOff size={12} />
                {t('call.hangup')}
              </button>
            </div>
          ) : null}

          {/* The drawer's panel is mounted once by PaneHost and moved into
              this slot. Promoting it to its own tab only changes the slot,
              so a terminal keeps its process and a file panel its state. */}
          {embeddedPane ? <PaneSlot paneId={embeddedPane.id} /> : null}


          {touchDevice && inputAvailable ? (
            mobileToolsOpen ? (
            <div
              ref={mobileDockRef}
              className={
                'pointer-events-none absolute z-20 flex flex-col gap-1 ' +
                (mobilePos ? '' : 'inset-x-0 bottom-3 items-center')
              }
              style={
                mobilePos ? { left: mobilePos.x, top: mobilePos.y } : undefined
              }
            >
              <div
                data-local-input="true"
                className="pointer-events-auto flex items-center gap-1 rounded-full border border-line bg-surface/90 p-1.5 shadow-lg backdrop-blur"
                onPointerDown={(event) => event.stopPropagation()}
                onPointerUp={(event) => event.stopPropagation()}
              >
                <button
                  type="button"
                  onPointerDown={mobileDockDown}
                  onPointerMove={mobileDockMove}
                  onPointerUp={mobileDockUp}
                  onPointerCancel={mobileDockUp}
                  className="grid h-8 w-7 cursor-move place-items-center text-muted"
                  title={t('session.quickActions')}
                  aria-label={t('session.quickActions')}
                >
                  <GripHorizontal size={13} />
                </button>
                <button
                  type="button"
                  onClick={toggleVirtualMouse}
                  className={
                    'btn h-8 gap-1.5 px-2.5 text-[11px] ' +
                    (virtualMouse ? 'btn-primary' : 'btn-quiet')
                  }
                  aria-pressed={virtualMouse}
                >
                  <MousePointer2 size={14} />
                  {t('session.virtualMouse')}
                </button>
                <button
                  type="button"
                  onClick={openKeyboard}
                  className="btn btn-quiet h-8 gap-1.5 px-2.5 text-[11px]"
                >
                  <Keyboard size={14} />
                  {t('session.virtualKeyboard')}
                </button>
                <button
                  type="button"
                  onClick={() => setMobileToolsOpen(false)}
                  className="grid h-8 w-7 place-items-center text-muted transition hover:text-ink"
                  title={t('session.mobileToolsHide')}
                  aria-label={t('session.mobileToolsHide')}
                >
                  <X size={14} />
                </button>
              </div>
              {virtualMouse ? (
                <div className="pointer-events-none max-w-[70vw] rounded-md border border-line bg-surface/85 px-2 py-1 text-center text-[10px] leading-relaxed text-muted backdrop-blur">
                  {t('session.virtualMouseHint')}
                </div>
              ) : null}
            </div>
            ) : (
              <button
                type="button"
                data-local-input="true"
                onClick={() => setMobileToolsOpen(true)}
                className="pointer-events-auto absolute right-0 top-1/2 z-30 flex h-14 w-9 -translate-y-1/2 items-center justify-center rounded-l-xl border border-r-0 border-line bg-surface/90 text-muted shadow-lg backdrop-blur transition hover:bg-panel hover:text-ink"
                title={t('session.mobileTools')}
                aria-label={t('session.mobileTools')}
                aria-expanded={false}
              >
                <Settings2 size={15} />
              </button>
            )
          ) : null}

          {textInputEnabled ? (
            <textarea
              ref={keyboardRef}
              data-remote-ime="true"
              aria-hidden
              tabIndex={-1}
              className="pointer-events-none absolute left-0 top-0 h-px w-px resize-none opacity-0"
              autoCapitalize="none"
              autoCorrect="off"
              spellCheck={false}
              onCompositionStart={() => {
                composingRef.current = true
              }}
              onCompositionEnd={(event) => {
                composingRef.current = false
                const value = event.currentTarget.value
                event.currentTarget.value = ''
                sendCommittedText(value)
              }}
              onInput={(event) => {
                // Composition updates arrive as `input` events too; the
                // commit is sent once, from compositionend.
                if (composingRef.current) return
                const value = event.currentTarget.value
                event.currentTarget.value = ''
                sendCommittedText(value)
              }}
            />
          ) : null}
        </div>
      </div>

      {/* First-use combo forwarding dialog. A remembered answer is stored in
          ui.json/localStorage; an unremembered one only mutes it for this
          page session. */}
      {comboPrompt ? (
        <div className="fixed inset-0 z-[90] flex items-center justify-center bg-black/45 p-4">
          <div
            role="dialog"
            aria-modal="true"
            aria-labelledby="combo-forward-title"
            className="w-[min(92vw,440px)] rounded-xl border border-line bg-surface p-4 shadow-2xl"
          >
            <h2
              id="combo-forward-title"
              className="text-[14px] font-medium text-ink"
            >
              {t('comboPrompt.title')}
            </h2>
            <p className="mt-2 text-[12px] leading-relaxed text-muted">
              {t('comboPrompt.body')}
            </p>
            <label className="mt-3 flex cursor-pointer items-start gap-2 text-[12px] text-ink">
              <input
                type="checkbox"
                checked={comboPrompt.remember}
                onChange={(event) =>
                  setComboPrompt((current) =>
                    current
                      ? { ...current, remember: event.target.checked }
                      : current,
                  )
                }
                className="mt-0.5"
              />
              <span>{t('comboPrompt.remember')}</span>
            </label>
            <div className="mt-4 flex justify-end gap-2">
              <button
                type="button"
                className="btn btn-quiet"
                onClick={() => answerComboPrompt(false)}
              >
                {t('comboPrompt.decline')}
              </button>
              <button
                type="button"
                className="btn btn-primary"
                onClick={() => answerComboPrompt(true)}
              >
                {t('comboPrompt.enable')}
              </button>
            </div>
          </div>
        </div>
      ) : null}

      <SessionToastBanner
        key={
          tab.toast === null || tab.toast === undefined
            ? 'none'
            : `${tab.toast.id}:${tab.toast.at}`
        }
        toast={tab.toast}
        label={toastLabel}
        onDismiss={(at) => {
          const current = useAppStore
            .getState()
            .tabs.find((item) => item.id === tab.id)?.toast
          if (current?.at === at) setTabToast(tab.id, null)
        }}
      />

    </div>
  )
}
