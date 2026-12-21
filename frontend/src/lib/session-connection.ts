import {
  MolinkClient,
  type ClientPhase,
  type CursorPosition,
  type CursorShape,
  type DisplayInfo,
  type SessionEvent,
  type SessionEventListener,
  type Welcome,
} from './client'
import type {
  DisconnectReason,
  ViewerActivity,
  ViewerState,
} from './viewer-state'
import type { Frame } from './protocol'
import type { TerminalControl } from './terminal'
import { FrameFlag } from './protocol'
import { isDiagRecordingEnabled, logDiag } from './diag-log'
import { createAudioPlayer, type AudioPlayer } from './audio'
import { ClipboardEcho } from './clipboard-echo'
import { lazyCapability, type LazyCapability } from './clipboard-lazy'
import { ClipboardFileSync } from './clipboard-sync'
import {
  RemoteClipboardSync,
  type ClipboardOfferPrompt,
} from './remote-clipboard'
import {
  applyFrameToSession,
  applyStreamFrameToSession,
  drawVideoToSession,
  forgetSessionScreenBuffer,
} from './screen-buffer'
import { forgetSessionFrames, noteSessionFrame } from './session-repaint'
import type { SessionToast, ToastTone } from './session-alerts'
import type {
  PresetApplied,
  SessionPresetMessage,
} from './session-presets'
import {
  normalizeSessionIntent,
  type SessionIntent,
} from './session-intent'
import { shellSession } from './shell-session'
import {
  localClipboardReadable,
  readLocalClipboardRichText,
} from './shell-clipboard'

export interface Stats {
  /** Frames that were actually painted in the last second. */
  fps: number
  /** Completed frame pulls (including empty frames) in the last second. */
  wireFps: number
  latencyMs: number | null
  /**
   * Bytes per second the session actually costs on the network. An AV1 patch
   * is decoded by the client core before it reaches the page, so the bytes the
   * page receives are several times the wire bytes; while the core reports a
   * wire rate, that rate is used instead of the received-byte count.
   */
  bytesPerSec: number
  frames: number
  /** Frames dropped as stale or overtaken in the last second. */
  dropped: number
}

export interface TabPatch {
  phase?: ClientPhase
  welcome?: Welcome | null
  frame?: Frame | null
  cursorShape?: CursorShape | null
  cursorPosition?: CursorPosition | null
  stats?: Stats
  error?: string | null
  errorCode?: string | null
  transport?: string
  /// Data path the picture takes: direct | p2p | relay | webrtc.
  path?: string
  /// The relay endpoint accepted this side; waiting for the host to join.
  relayJoining?: boolean
  /// The client core decoded an AV1 patch within the last few seconds.
  av1Active?: boolean
  /// Host is sending its low-delay H.264 stream (no tile image underneath).
  streamCodec?: string
  /// Stream codecs the host can encode and this page can decode.
  codecOptions?: string[]
  /// Codecs this viewer can encode/decode but the host has no encoder for.
  codecsRefused?: string[]
  /// The host's global stream codec preference.
  codecPreference?: string
  /// False when the pinned encoder cannot run here; `codecError` names it.
  codecAvailable?: boolean
  codecError?: string
  /// True when the wire carries AV1 only, not AV1 patches over a tile image.
  av1Full?: boolean
  av1WireBytes?: number
  av1DecodedBytes?: number
  /// Host-reported capture rate and encoder build time (EMA).
  hostFps?: number
  hostBuildMs?: number
  /// The host's own capture verdict from the same once-a-second message.
  hostCaptureState?: string
  /// The host applied the viewer-owned preset; actual fps/codec/chroma.
  appliedPreset?: PresetApplied
  notice?: string | null
  approvalDeadline?: number | null
  retryAt?: number | null
  controlEnabled?: boolean
  clipboardEnabled?: boolean
  /// Remote clipboard selection behind the "取出" banner, or its progress.
  clipboardOffer?: ClipboardOfferPrompt | null
  /// Transient corner message for a feature-level failure.
  toast?: SessionToast | null
  label?: string
  displayIndex?: number
  /// Connected(viewer) sub-state: playing while pictures arrive, waiting
  /// while the host has no new picture (last frame stays on screen).
  viewerActivity?: ViewerActivity
  /// 5 s without a real picture: corner watermark, still connected.
  lowFpsWatermark?: boolean
  /// Why the viewer is disconnected (connect timeout / closed / heartbeat).
  disconnectReason?: DisconnectReason | null
  disconnectDetail?: string | null
}

export interface SessionSink {
  onPatch: (patch: TabPatch) => void
  /// Remote clipboard text, plus the `text/html` fragment when the host's
  /// clipboard published one next to it.
  onClipboard: (text: string, html?: string) => void
  /// A failure reported by the connection. The store routes it either to the
  /// session banner or to the tab's toast; the connection does not decide.
  onFailure: (message: string, code?: string | null, tone?: ToastTone) => void
}

const emptyStats = (): Stats => ({
  fps: 0,
  wireFps: 0,
  latencyMs: null,
  bytesPerSec: 0,
  frames: 0,
  dropped: 0,
})

/// One tab's WebSocket connection plus its one-second statistics windows.
export class SessionConnection {
  private readonly client = new MolinkClient()
  private frameTimes: number[] = []
  private packetTimes: number[] = []
  private byteWindow: { t: number; n: number }[] = []
  private latency: number | null = null
  private frames = 0
  private lastWirePatch = 0
  private clipboardTimer: number | null = null
  private lastClipboard = ''
  /// The `text/html` that travelled with [lastClipboard]. Kept separately so a
  /// copy of the same text from a rich source still updates the host, while the
  /// echo comparison stays keyed on the text the host uses.
  private lastClipboardHtml = ''
  /// Document-level `copy` listener: the only in-page signal that a copy
  /// happened when the value is identical to the previous one.
  private clipboardCopyListener: (() => void) | null = null
  private clipboardFailures = 0
  private clipboardRetryAt = 0
  private dropTimes: number[] = []
  private av1Timer: number | null = null
  /// Wire rate reported by the client core with its codec stat, and when it
  /// arrived. Only the core sees the host's packets before transcoding.
  private wireRate: number | null = null
  private wireRateAt = 0
  /// Audio playback lives with the connection so a background tab keeps
  /// playing; created from the format the welcome announced.
  private player: AudioPlayer | null = null
  /// When the last audio packet arrived, for the stall watchdog below.
  private lastAudioAt = 0
  private audioWatchdog: number | null = null
  private audioVolume = 0.8
  private audioFormat:
    | { sampleRate: number; channels: number; codec?: string }
    | null = null
  /// Host accepts per-second viewer health reports (welcome.viewer_stats).
  private viewerStats = false
  /// Viewer-owned preset waiting for the welcome. Sending it before the first
  /// frame means the host starts on the viewer's tier instead of its default.
  private pendingPreset: SessionPresetMessage | null = null
  private presetTimer: number | null = null
  private viewerTimer: number | null = null
  private clipboardEnabled = true
  /// Delayed file rendering advertised by the current host, or null when it
  /// must take the eager upload path.
  private clipboardLazy: LazyCapability | null = null
  /// The current host serves clipboard-pull, so remote files arrive through
  /// `clipboard-sync.files` instead of the path-based legacy download.
  private clipboardPull = false
  /// Per-session echo table: host paths this machine wrote (and the
  /// descriptors it offered) are skipped when the remote reports them back.
  /// Scoped to this tab, not shared through localStorage across sessions.
  private readonly clipboardEcho: ClipboardEcho
  /// This viewer's machine name/ID, sent in hello so the shared chat can
  /// attribute its messages. Empty for a plain browser.
  private clientName = ''
  private clientId = ''
  /// Six-digit TOTP for the current attempt only; never persisted.
  private totp = ''
  /// Sticky across manual reconnects (Windows 7 forces TCP, and the user may
  /// have checked "force relay").
  private forceRelay = false
  /// The active tab keeps the full-rate pull loop in SessionView; every other
  /// live tab pulls slowly here. Frames still land in that session's composited
  /// buffer, so switching back is instant instead of a black canvas.
  private foreground = true
  /// Purpose this page was opened for. Reconnects keep it, so a files/chat/
  /// terminal tab never re-subscribes to the picture.
  private intent: SessionIntent = 'desktop'
  private backgroundTimer: number | null = null
  /// Files copied on this machine are pushed to every remote session, in the
  /// background too. Only the file panel's own uploads pause it.
  private fileSync: ClipboardFileSync | null = null
  private fileSyncTimer: number | null = null
  private fileSyncPaused = false
  /// Remote clipboard files -> this machine's clipboard. Only created when
  /// this page belongs to the local core; a remote browser has no loopback
  /// route to the staging APIs.
  private remoteClipboard: RemoteClipboardSync | null = null
  /// The last time frame metadata was pushed into the store, and its shape.
  /// The canvas repaints from session-repaint.ts; React only needs the frame
  /// for sizes/codec labels and the stats panel, so updating it per wire frame
  /// re-rendered the whole session view 30 times a second.
  private lastFramePatchAt = 0
  private lastFrameSignature = ''
  /// "host:port" for the diagnostics buffer; the tab id alone is meaningless
  /// once the tab is closed.
  private target = ''

  /// The `host:port` this session talks to. Used to scope per-device state
  /// (upload resume offsets) so two hosts never share a key.
  get targetKey(): string {
    return this.target
  }
  /// The last welcome, for the diagnostics export header (host version) and
  /// to know whether the session is live.
  private lastWelcome: Welcome | null = null
  /// Frame drops are aggregated: one entry per burst, not one per frame.
  private dropLogAt = 0
  private dropLogCount = 0
  /// The retry path announces "connecting" twice (once before the timer, once
  /// when the socket opens); only a change is worth a log line.
  private lastLoggedPhase = ''
  private lastLoggedViewerState = ''
  private readonly listeners = new Set<SessionEventListener>()

  constructor(
    private readonly sink: SessionSink,
    /// Tab id owning the composited back buffer. It outlives this component,
    /// so a tab switch can paint immediately.
    private readonly sessionKey = '',
  ) {
    this.clipboardEcho = new ClipboardEcho(undefined, undefined, sessionKey)
    this.client.setHandlers({
      onPhase: (phase, detail) => {
        const phaseKey = `${phase}|${detail ?? ''}`
        if (phaseKey !== this.lastLoggedPhase) {
          this.lastLoggedPhase = phaseKey
          logDiag(
            phase === 'error'
              ? 'error'
              : phase === 'disconnected'
                ? 'warn'
                : 'info',
            'session.phase',
            detail ?? undefined,
            { phase, target: this.target || undefined },
          )
        }
        if (phase === 'error') {
          this.stopBackgroundPull()
          this.stopFileSync()
          this.sink.onPatch({
            phase,
            error: detail ?? 'connection failed',
            notice: null,
            approvalDeadline: null,
            frame: null,
            relayJoining: false,
          })
          return
        }
        if (phase === 'disconnected') {
          this.stopBackgroundPull()
          this.stopFileSync()
          this.sink.onPatch({
            phase,
            error: null,
            errorCode: null,
            notice: 'connection_lost',
            relayJoining: false,
          })
          return
        }
        if (phase === 'live') {
          this.sink.onPatch({
            phase,
            error: null,
            errorCode: null,
            notice: null,
            approvalDeadline: null,
            retryAt: null,
            relayJoining: false,
            disconnectReason: null,
            disconnectDetail: null,
          })
          this.startClipboardSync()
          if (!this.foreground) this.startBackgroundPull()
          this.startFileSync()
          return
        }
        this.stopBackgroundPull()
        this.sink.onPatch({
          phase,
          ...(phase === 'connecting'
            ? {
                error: null,
                errorCode: null,
                notice: null,
                relayJoining: false,
                disconnectReason: null,
                disconnectDetail: null,
                lowFpsWatermark: false,
              }
            : {}),
        })
      },
      onViewerState: (state: ViewerState) => {
        const summary =
          state.phase === 'connected'
            ? `${state.phase}|${state.activity}|${state.watermark ? 1 : 0}`
            : state.phase === 'disconnected'
              ? `${state.phase}|${state.reason}|${state.detail}`
              : state.phase
        if (summary !== this.lastLoggedViewerState) {
          this.lastLoggedViewerState = summary
          logDiag(
            state.phase === 'disconnected' ? 'warn' : 'info',
            'viewer.state',
            summary,
            { target: this.target || undefined },
          )
        }
        if (state.phase === 'connected') {
          this.sink.onPatch({
            viewerActivity: state.activity,
            lowFpsWatermark: state.watermark,
          })
        } else if (state.phase === 'disconnected') {
          this.sink.onPatch({
            viewerActivity: 'waiting',
            lowFpsWatermark: false,
            disconnectReason: state.reason,
            disconnectDetail: state.detail,
          })
        } else if (state.phase === 'connecting') {
          this.sink.onPatch({
            viewerActivity: 'waiting',
            lowFpsWatermark: false,
            disconnectReason: null,
            disconnectDetail: null,
          })
        } else {
          this.sink.onPatch({
            lowFpsWatermark: false,
            disconnectReason: null,
            disconnectDetail: null,
          })
        }
      },
      onAccessRequested: () => {
        logDiag('info', 'session.access-requested', undefined, {
          target: this.target || undefined,
        })
        this.sink.onPatch({
          phase: 'connecting',
          error: null,
          errorCode: null,
          notice: 'waiting_approval',
          approvalDeadline: Date.now() + 60_000,
          relayJoining: false,
        })
      },
      onWelcome: (welcome) => {
        this.lastWelcome = welcome
        // The session is live again (first connect or a reconnect after the
        // page gave up); the next terminal end may release the shell again.
        shellSession.markLive()
        this.clipboardLazy = lazyCapability(welcome)
        this.clipboardPull = welcome.clipboard_pull === true
        if (welcome.clipboard_nested_rdp === true) {
          // The host is running an inner RDP client. This is a badge, not a
          // capability cut: nested files now stream through the OLE data
          // object and lazy/stream mode stays available.
          logDiag('info', 'clipboard.nested', 'inner RDP session owns the clipboard', {
            target: this.target || undefined,
          })
        }
        const format = welcome.audio_format
        this.audioFormat =
          format !== undefined && format !== null
            ? {
                // `rate` is the current name; older hosts only send
                // sample_rate. A missing format falls back to 48 kHz stereo,
                // which is what those hosts always sent.
                sampleRate: format.rate || format.sample_rate || 48000,
                channels: format.channels || 2,
                codec: format.codec,
              }
            : null
        this.viewerStats = welcome.viewer_stats === true
        this.startViewerStats()
        // The computer name is the user-facing identity. The device ID is a
        // phase-2 server registration concept and is only a fallback.
        const label = welcome.device_name || welcome.device_id
        // The shell names the recent-host row after the machine, not the
        // address the user typed. An empty name leaves the stored label alone.
        shellSession.notifyHostName(welcome.device_name ?? '')
        logDiag('info', 'session.welcome', label || this.target, {
          target: this.target || undefined,
          host: label || undefined,
          version: welcome.version,
          protocol: welcome.protocol,
          transport: welcome.transport,
          path: welcome.transport_path,
          codec: welcome.tiles.codec,
          quality: welcome.tiles.quality,
          screen: `${welcome.tiles.screen_w}x${welcome.tiles.screen_h}`,
          backend: welcome.tiles.backend,
          stream: welcome.stream_codecs?.join(',') || undefined,
          preferred: welcome.codec_preference,
          display: welcome.display_index,
        })
        this.sink.onPatch({
          welcome,
          displayIndex: welcome.display_index ?? 0,
          ...(label ? { label } : {}),
        })
        // The host is live now; hand it the viewer's tier before the first
        // frame so a session never opens on the host's own default.
        this.flushPreset()
        // The recording switch is page-local; a host that the user switched
        // off stays off on the next connect. Only "off" is mirrored here:
        // turning it on is an explicit settings action.
        if (!isDiagRecordingEnabled()) this.client.setLoggingEnabled(false)
      },
      onDisplay: (index, displays) => {
        const patch: TabPatch = { displayIndex: index }
        // A hotplug/resize/rotate broadcast replaces the welcome's monitor
        // list. Updating the tiles size as well keeps the resolution selector
        // in step with the new mode until the first frame in it arrives.
        if (displays !== undefined && displays.length > 0 &&
            this.lastWelcome !== null) {
          const current: DisplayInfo | undefined = displays.find(
            (display) => display.index === index,
          )
          patch.welcome = {
            ...this.lastWelcome,
            displays,
            display_index: index,
            tiles: current
              ? {
                  ...this.lastWelcome.tiles,
                  screen_w: current.width,
                  screen_h: current.height,
                }
              : this.lastWelcome.tiles,
          }
        }
        this.sink.onPatch(patch)
      },
      onWireFrame: () => {
        const now = performance.now()
        this.packetTimes.push(now)
        // Empty frames paint nothing, so without this a static screen would
        // leave the auto controller without a link-rate signal.
        if (now - this.lastWirePatch >= 500) {
          this.lastWirePatch = now
          this.sink.onPatch({ stats: this.snapshot(now) })
        }
      },
      onFrame: (frame, bytes, bitmaps) => {
        // Compose into the session buffer even while the tab is in the
        // background: the pull loop keeps every live tab current, and a
        // switch then shows the last picture instead of an empty canvas.
        if (bitmaps !== undefined && bitmaps.length > 0) {
          applyStreamFrameToSession(this.sessionKey, frame, bitmaps)
        } else {
          applyFrameToSession(this.sessionKey, frame)
        }
        // Wake the canvas directly: this is the per-frame path and must not
        // wait for a React render.
        noteSessionFrame(this.sessionKey)
        const now = performance.now()
        this.frames += 1
        this.frameTimes.push(now)
        this.byteWindow.push({ t: now, n: bytes })
        // Sizes, codec and "first picture" are what the view needs from the
        // frame; push those immediately, but throttle the rest so a 30 fps
        // stream does not re-render the session chrome 30 times a second.
        const signature = `${frame.codec}:${frame.screenW}x${frame.screenH}:` +
          `${(frame.flags & FrameFlag.keyframe) !== 0 ? 1 : 0}`
        if (
          this.frames === 1 ||
          signature !== this.lastFrameSignature ||
          now - this.lastFramePatchAt >= 500
        ) {
          this.lastFrameSignature = signature
          this.lastFramePatchAt = now
          this.sink.onPatch({ frame, stats: this.snapshot(now) })
        }
      },
      onRemoteVideo: (video) => {
        // The RTC track is whole pictures: paint each decoded frame into the
        // session buffer and let the canvas component repaint from it, so the
        // cursor overlay, input mapping and fullscreen keep one code path.
        const paint = () => {
          if (video.readyState >= 2) {
            const frame = drawVideoToSession(this.sessionKey, video)
            if (frame !== null) {
              noteSessionFrame(this.sessionKey)
              const now = performance.now()
              this.frames += 1
              this.frameTimes.push(now)
              const signature = `${frame.screenW}x${frame.screenH}`
              if (
                this.frames === 1 ||
                signature !== this.lastFrameSignature ||
                now - this.lastFramePatchAt >= 500
              ) {
                this.lastFrameSignature = signature
                this.lastFramePatchAt = now
                this.sink.onPatch({ frame, stats: this.snapshot(now) })
              }
            }
          }
          video.requestVideoFrameCallback(paint)
        }
        video.requestVideoFrameCallback(paint)
      },
      onVideoPath: (path) => {
        if (path !== null) this.sink.onPatch({ path })
      },
      onLatency: (ms) => {
        this.latency = ms
        this.sink.onPatch({ stats: this.snapshot() })
      },
      onError: (message, code) => {
        logDiag('error', 'session.error', message, {
          target: this.target || undefined,
          code: code ?? undefined,
        })
        // The store decides whether this is one feature's failure (clipboard,
        // an input event, a file action) or the session's. A clipboard error
        // used to land in `tab.error`, which offered "reconnect" while the
        // link was perfectly healthy.
        this.sink.onFailure(message, code ?? null)
      },
      onTransport: (mode, path, protocol) => {
        logDiag('info', 'session.transport', undefined, {
          target: this.target || undefined,
          mode,
          path,
          protocol,
        })
        this.sink.onPatch({
          transport: mode,
          relayJoining: false,
          ...(path ? { path } : {}),
          ...(protocol ? { protocol } : {}),
        })
      },
      onRelayProgress: (stage) => {
        logDiag('info', 'session.relay-progress', stage, {
          target: this.target || undefined,
        })
        this.sink.onPatch({ relayJoining: true })
      },
      onCodec: (info) => {
        // Patches arrive continuously while a lossy preset is in use; the
        // badge disappears if none have arrived for five seconds.
        if (this.av1Timer !== null) window.clearTimeout(this.av1Timer)
        if (info.wireRate > 0) {
          this.wireRate = info.wireRate
          this.wireRateAt = performance.now()
        }
        this.sink.onPatch({
          av1Active: true,
          av1Full: info.fullFrame,
          av1WireBytes: info.wireBytes,
          av1DecodedBytes: info.decodedBytes,
        })
        this.av1Timer = window.setTimeout(() => {
          this.av1Timer = null
          this.sink.onPatch({ av1Active: false })
        }, 10000)
      },
      onStreamVideo: (codec) => {
        logDiag('info', 'session.stream', undefined, {
          target: this.target || undefined,
          codec,
        })
        this.sink.onPatch({ streamCodec: codec })
      },
      onStreamEpoch: (_epoch, mode) => {
        // Keep the last frame through a tile <-> video epoch hand-over. The
        // host starts every new epoch with a keyframe; until it arrives the
        // viewer is connected.waiting with the previous picture still visible
        // (no black flash). The stream reference chain is dropped by the
        // client's stream-epoch handler.
        logDiag('info', 'session.stream-epoch', undefined, {
          target: this.target || undefined,
          mode,
        })
      },
      onCodecOptions: (options) => this.sink.onPatch({ codecOptions: options }),
      onCodecRefusals: (codecs) =>
        this.sink.onPatch({ codecsRefused: codecs }),
      onCodecPreference: (value) => {
        logDiag('info', 'session.preferred-codec', undefined, {
          target: this.target || undefined,
          value,
        })
        this.sink.onPatch({ codecPreference: value })
      },
      onCodecStatus: (available, codec) => {
        logDiag(available ? 'info' : 'warn', 'session.codec-status', undefined, {
          target: this.target || undefined,
          codec,
          available,
        })
        this.sink.onPatch({ codecAvailable: available, codecError: codec })
      },
      onSessionPresetApplied: (applied) =>
        this.sink.onPatch({ appliedPreset: applied }),
      onCursor: (cursorShape) => this.sink.onPatch({ cursorShape }),
      onCursorPosition: (cursorPosition) =>
        this.sink.onPatch({ cursorPosition }),
      onRetryScheduled: (atMs) => {
        logDiag('warn', 'session.retry-scheduled', undefined, {
          target: this.target || undefined,
          waitMs: Math.max(0, atMs - Date.now()),
        })
        this.sink.onPatch({
          phase: 'disconnected',
          notice: 'connection_lost',
          retryAt: atMs,
        })
      },
      onFrameDropped: () => {
        // Recorded as a congestion signal for the frame-rate controller in
        // SessionView, which owns the single host-wide rate decision.
        this.dropTimes.push(performance.now())
        // The same signal goes to the diagnostics buffer, but aggregated: a
        // lossy link drops many frames a second and one entry per drop would
        // flush the ring in seconds.
        this.dropLogCount += 1
        const now = performance.now()
        if (this.dropLogAt === 0 || now - this.dropLogAt >= 5000) {
          logDiag('info', 'frame.dropped', undefined, {
            target: this.target || undefined,
            count: this.dropLogCount,
            windowMs:
              this.dropLogAt === 0 ? undefined : Math.round(now - this.dropLogAt),
          })
          this.dropLogAt = now
          this.dropLogCount = 0
        }
      },
      onCaptureStats: (info) =>
        this.sink.onPatch({
          hostFps: info.fps,
          hostBuildMs: info.buildMs,
          hostCaptureState: info.state,
        }),
      onClipboard: (text, html) => {
        // The remote clipboard now holds text, so a virtual file mount (and
        // any over-limit file offer) describes something that is no longer
        // there. Do this even when text sync is switched off for this tab.
        this.remoteClipboard?.handleRemoteText()
        if (!this.clipboardEnabled) return
        // Only the remote the user is actively working in may write the local
        // clipboard; otherwise several tabs fight over it. Local -> remote
        // still broadcasts from every session below.
        if (!this.foreground) return
        // Do not require page focus: the whole point is to paste on this
        // machine after copying on the remote, which usually happens after
        // switching away. The write itself is still guarded by the sink.
        // Remember what we just wrote so the poll does not echo it back.
        this.lastClipboard = text
        this.sink.onClipboard(text, html)
      },
      onSessionEvent: (event: SessionEvent) => {
        if (event.kind === 'file') {
          this.fileSync?.handleMessage(event.message)
          // The remote clipboard staging owns some transfers on this same
          // channel. A message it started must not reach the files panel,
          // which would otherwise add it to its download state.
          if (this.remoteClipboard?.handleMessage(event.message) === true) {
            return
          }
        }
        if (event.kind === 'file-chunk') {
          if (this.remoteClipboard?.handleChunk(
            event.id, event.offset, event.data,
          ) === true) {
            return
          }
        }
        if (event.kind === 'clipboard-files') {
          // The pull-capable host sends the same selection twice (ids for the
          // local writer, paths for the browser fallback); do not download it
          // both ways.
          if (this.clipboardPull !== true) {
            this.remoteClipboard?.handleFiles(event.files)
          }
        }
        if (event.kind === 'clipboard-pull-files') {
          this.remoteClipboard?.handleOffer(
            event.files,
            event.omitted ?? 0,
            {
              token: event.batch,
              index: event.batchIndex,
              count: event.batchCount,
            },
            event.image,
          )
          // The files panel still needs the path list, which the host sends
          // as the legacy `clipboard` message. Nothing to forward here.
          return
        }
        if (event.kind === 'clipboard-pull-chunk') {
          if (this.remoteClipboard?.handlePullChunk(
            event.id, event.status, event.offset, event.data,
          ) === true) {
            return
          }
        }
        if (event.kind === 'audio-resume') {
          // The host stopped sending during a silent stretch and is about to
          // resume. A new rate/channels/codec means the audio settings (or the
          // negotiated codec) changed, and the existing player would either
          // play the next packet at the wrong pitch or hand an Opus packet to
          // an AudioBuffer: rebuild it with the advertised format.
          if (event.rate !== undefined && event.channels !== undefined) {
            const current = this.audioFormat
            const codec = event.codec ?? current?.codec
            if (
              current === null ||
              current.sampleRate !== event.rate ||
              current.channels !== event.channels ||
              current.codec !== codec
            ) {
              this.audioFormat = {
                sampleRate: event.rate,
                channels: event.channels,
                codec,
              }
              if (this.player !== null) {
                this.player.stop()
                this.player = createAudioPlayer(
                  this.audioFormat,
                  this.audioVolume,
                )
                void this.player.start()
              }
            }
          }
          this.player?.reset()
        }
        if (event.kind === 'audio') {
          this.lastAudioAt = performance.now()
          this.player?.push(event.data)
        }
        for (const listener of this.listeners) listener(event)
      },
    })
  }

  /// Chat, files and other session-scoped events. Returns an unsubscribe.
  addListener(listener: SessionEventListener): () => void {
    this.listeners.add(listener)
    return () => this.listeners.delete(listener)
  }

  /// Terminal control on this session's connection (docs/protocol.md §4.1.4).
  /// Returns false when the session has no live transport; the caller redraws
  /// on the next welcome instead of losing the request silently.
  sendTerminalControl(message: TerminalControl): boolean {
    return this.client.sendTerminalControl(message)
  }

  /// Keystrokes or paste bytes for one terminal, as a `terminal_data` packet.
  sendTerminalInput(id: number, data: Uint8Array): boolean {
    return this.client.sendTerminalInput(id, data)
  }

  /// Whether this connection may carry the terminal channel. Hosts older than
  /// the channel negotiation carry it too: without a declared set the session
  /// gets every host channel, and the terminal switch is applied host-side.
  terminalChannel(): boolean {
    const channels = this.lastWelcome?.channels
    if (channels === undefined) return true
    return channels.terminal === true
  }

  /// Text clipboard sync is a privacy-sensitive feature; the floating toolbar
  /// exposes it as a per-session switch.
  setClipboardEnabled(enabled: boolean): void {
    this.clipboardEnabled = enabled
    if (!enabled) {
      this.stopClipboardSync()
      return
    }
    this.startClipboardSync()
  }

  /// Enable local file clipboard -> this remote. Called for every session
  /// when the UI runs on the local core; the token provider is evaluated per
  /// poll because the local session token may arrive after boot.
  enableClipboardFileSync(token: () => string): void {
    if (this.fileSync !== null) return
    this.fileSync = new ClipboardFileSync(
      () => this,
      token,
      (message) => {
        logDiag('warn', 'clipboard.file', message, {
          target: this.target || undefined,
        })
        this.sink.onFailure(message, message)
      },
      {
        capability: () => this.clipboardLazy,
        echo: this.clipboardEcho,
        onNestedRdp: () => {
          // Informational only. Current hosts read a file copied inside the
          // nested desktop through the OLE data object, so the lazy/stream
          // capability must stay enabled.
          logDiag('info', 'clipboard.nested', 'inner RDP session owns the clipboard', {
            target: this.target || undefined,
          })
        },
      },
    )
  }

  /// Remote files copied on the host, put on this machine's clipboard. Only
  /// called when the page and the core are on the same machine (localMode),
  /// and only takes effect when the user enabled the setting.
  ///
  /// `options.useVirtual` reports whether the local core can mount the files
  /// (FUSE) so copying transfers nothing; `useVirtual` is consulted per
  /// announcement, so toggling the setting works without reconnecting.
  enableRemoteClipboardSync(
    token: () => string,
    enabled: boolean,
    options: {
      useVirtual?: () => boolean
      noteVirtualFallback?: () => boolean
      onPrompt?: (prompt: ClipboardOfferPrompt | null) => void
      /// `memory` is for a viewer page served from *another* machine: there is
      /// no local core to stage into, so a pulled image is written straight
      /// into this browser's clipboard.
      stage?: 'core' | 'memory'
      writeImage?: (png: Uint8Array, text: string) => Promise<void>
    } = {},
  ): void {
    if (this.remoteClipboard !== null) {
      this.remoteClipboard.setEnabled(enabled)
      return
    }
    this.remoteClipboard = new RemoteClipboardSync(
      () => this,
      token,
      (message) => {
        logDiag('warn', 'clipboard.remote', message, {
          target: this.target || undefined,
        })
        this.sink.onFailure(message, message)
      },
      (count) => {
        logDiag('info', 'clipboard.remote', `applied ${count} file(s)`, {
          target: this.target || undefined,
        })
      },
      this.clipboardEcho,
      {
        usePull: () => this.clipboardPull,
        useVirtual: options.useVirtual,
        noteVirtualFallback: options.noteVirtualFallback,
        onPrompt: options.onPrompt,
        stage: options.stage,
        writeImage: options.writeImage,
      },
    )
    this.remoteClipboard.setEnabled(enabled)
  }

  setRemoteClipboardEnabled(enabled: boolean): void {
    this.remoteClipboard?.setEnabled(enabled)
  }

  /// The virtual-paste setting changed; release a mount that is already up.
  setClipboardVirtualEnabled(enabled: boolean): void {
    if (!enabled) this.remoteClipboard?.disableVirtual()
  }

  /// Banner actions for an over-limit remote clipboard selection.
  downloadClipboardOffer(): void {
    this.remoteClipboard?.downloadOffer()
  }

  cancelClipboardOffer(): void {
    this.remoteClipboard?.cancelOffer()
  }

  dismissClipboardOffer(): void {
    this.remoteClipboard?.dismissOffer()
  }

  /// The files panel uploads through the same ids, and its downloads use the
  /// same `sending`/`eof` messages; pause both automatic clipboard syncs while
  /// it is open so the consumers cannot race.
  setFilePanelOpen(open: boolean): void {
    this.fileSyncPaused = open
    this.remoteClipboard?.setPaused(open)
  }

  /// Files dropped onto the remote picture: upload them, put them on the
  /// remote clipboard and paste them into the focused remote window.
  uploadDroppedFiles(files: File[], pasteAfterUpload: boolean): void {
    if (files.length === 0) return
    if (this.fileSync === null) {
      // A remote-browser session has no local clipboard API; the drop still
      // works, so create the transfer helper without a token.
      this.fileSync = new ClipboardFileSync(
        () => this,
        () => '',
        (message) => {
          logDiag('warn', 'clipboard.file', message, {
            target: this.target || undefined,
          })
          this.sink.onFailure(message, message)
        },
        {
          capability: () => this.clipboardLazy,
          echo: this.clipboardEcho,
          onNestedRdp: () => {
            // Same informational contract as the polling file sync.
            logDiag('info', 'clipboard.nested', 'inner RDP session owns the clipboard', {
              target: this.target || undefined,
            })
          },
        },
      )
    }
    void this.fileSync.uploadFiles(files, pasteAfterUpload)
  }

  private startFileSync(): void {
    if (this.fileSync === null || this.fileSyncTimer !== null) return
    this.fileSyncTimer = window.setInterval(() => {
      if (this.fileSyncPaused || !this.client.isLive()) return
      // Like text, a local file selection belongs to the session the user is
      // currently looking at. A background tab must not offer it too.
      if (!this.foreground) return
      void this.fileSync?.poll()
    }, 1200)
  }

  private stopFileSync(): void {
    if (this.fileSyncTimer !== null) {
      window.clearInterval(this.fileSyncTimer)
      this.fileSyncTimer = null
    }
    this.fileSync?.reset()
    this.remoteClipboard?.reset()
  }

  /// Once a second, tell the host how this viewer is actually doing. The host
  /// halves large pictures when the client cannot consume full detail, which
  /// is what stops the 5 fps / 13 MB/s oscillation on a slow host.
  private startViewerStats(): void {
    if (!this.viewerStats || this.viewerTimer !== null) return
    this.viewerTimer = window.setInterval(() => {
      const stats = this.snapshot()
      this.client.sendViewerStats(stats.fps, stats.dropped, stats.bytesPerSec)
    }, 1000)
  }

  private stopViewerStats(): void {
    if (this.viewerTimer === null) return
    window.clearInterval(this.viewerTimer)
    this.viewerTimer = null
  }

  private snapshot(now = performance.now()): Stats {
    while (this.frameTimes.length > 0 && now - this.frameTimes[0]! > 1000) {
      this.frameTimes.shift()
    }
    while (this.packetTimes.length > 0 && now - this.packetTimes[0]! > 1000) {
      this.packetTimes.shift()
    }
    while (this.byteWindow.length > 0 && now - this.byteWindow[0]!.t > 1000) {
      this.byteWindow.shift()
    }
    while (this.dropTimes.length > 0 && now - this.dropTimes[0]! > 1000) {
      this.dropTimes.shift()
    }
    // A codec stat is current for a few seconds: a static screen stops
    // producing patches, and the last wire rate is then still the best
    // description of what the session costs.
    const currentWireRate =
      this.wireRate !== null && now - this.wireRateAt < 4000
        ? this.wireRate
        : null
    return {
      fps: this.frameTimes.length,
      wireFps: this.packetTimes.length,
      latencyMs: this.latency,
      bytesPerSec:
        currentWireRate ??
        this.byteWindow.reduce((sum, item) => sum + item.n, 0),
      frames: this.frames,
      dropped: this.dropTimes.length,
    }
  }

  connect(host: string, port: number, token: string,
          requestAccess = false, deviceId = '', forceRelay?: boolean,
          clientName?: string, clientId?: string, totp?: string,
          intent?: SessionIntent): void {
    // Keep the identity and TCP-only choice across manual reconnects; only the
    // first connect supplies them.
    if (forceRelay !== undefined) this.forceRelay = forceRelay
    if (clientName !== undefined) this.clientName = clientName
    if (clientId !== undefined) this.clientId = clientId
    // The page purpose outlives a reconnect: a files/chat/terminal tab must
    // not turn back into a desktop viewer after a network drop.
    if (intent !== undefined) this.intent = normalizeSessionIntent(intent)
    // Kept only for this attempt: a TOTP is good for 30 seconds and must not
    // survive into a later reconnect.
    this.totp = totp ?? ''
    this.target = `${host}:${port}`
    this.dropLogAt = 0
    this.dropLogCount = 0
    this.lastLoggedPhase = ''
    // Never record the code itself: "code" only says how this session
    // authenticated.
    logDiag('info', 'session.connect', undefined, {
      target: this.target,
      auth:
        token.trim() !== ''
          ? 'code'
          : requestAccess
            ? 'request'
            : 'none',
      path: this.forceRelay ? 'relay-only' : 'auto',
      tab: this.sessionKey || undefined,
      device: deviceId || undefined,
    })
    this.stopBackgroundPull()
    this.stopFileSync()
    this.stopClipboardSync()
    this.lastClipboard = ''
    this.clipboardFailures = 0
    this.clipboardRetryAt = 0
    this.dropTimes = []
    this.frameTimes = []
    this.packetTimes = []
    this.byteWindow = []
    this.latency = null
    this.wireRate = null
    this.wireRateAt = 0
    this.stopViewerStats()
    this.stopAv1Indicator()
    forgetSessionScreenBuffer(this.sessionKey)
    forgetSessionFrames(this.sessionKey)
    this.frames = 0
    this.lastWirePatch = 0
    this.lastFramePatchAt = 0
    this.lastFrameSignature = ''
    this.sink.onPatch({
      stats: emptyStats(),
      error: null,
      notice: null,
      frame: null,
    })
    this.client.connect(host, port, token, requestAccess, deviceId,
                        this.forceRelay, this.clientName, this.clientId,
                        this.totp, this.intent)
  }

  private stopAv1Indicator(): void {
    if (this.av1Timer !== null) {
      window.clearTimeout(this.av1Timer)
      this.av1Timer = null
    }
    this.sink.onPatch({ av1Active: false })
  }

  disconnect(): void {
    this.stopAudio()
    this.stopViewerStats()
    this.stopAv1Indicator()
    this.stopBackgroundPull()
    this.stopFileSync()
    this.stopClipboardSync()
    this.client.stopSession()
    // Release the composited picture and its repaint listeners with the
    // session; a later reconnect/tab builds a fresh canvas.
    forgetSessionScreenBuffer(this.sessionKey)
    forgetSessionFrames(this.sessionKey)
    // Closing the tab (or logging out) is the user deciding the session is
    // over; the Android shell can release the foreground service.
    shellSession.notifyEnded('user')
  }

  /// Called when this tab becomes (or stops being) the visible one. The
  /// inactive tabs keep pulling at 1 fps so their back buffer and stored frame
  /// stay current and the session never goes idle; only the foreground view
  /// pulls at full rate.
  setForeground(active: boolean): void {
    if (this.foreground === active) return
    this.foreground = active
    this.client.setForeground(active)
    if (active) {
      this.stopBackgroundPull()
      // The full-rate pull loop is owned by SessionView. The session buffer
      // already holds the last picture, so a fresh frame is enough: forcing a
      // keyframe here made every tab switch re-encode the whole screen (and a
      // full-screen AV1 keyframe is expensive on the host).
      this.client.requestFrame()
      // Focus also pulls the remote clipboard once, so a text copied while
      // this tab was in the background becomes available locally.
      this.client.requestClipboard()
      // And the reverse: this tab is now the only one that may send the local
      // clipboard, so give it the current value (text and files) immediately
      // instead of waiting for the next local copy.
      if (this.client.isLive()) {
        this.syncLocalClipboard(true)
        if (!this.fileSyncPaused) void this.fileSync?.poll(true)
      }
    } else if (this.client.isLive()) {
      this.startBackgroundPull()
    }
  }

  private startBackgroundPull(): void {
    if (this.backgroundTimer !== null) return
    // A panel-only page has no picture to keep warm.
    if (this.intent !== 'desktop') return
    this.backgroundTimer = window.setInterval(() => {
      if (!this.client.isLive()) return
      this.client.requestFrame()
    }, 1000)
  }

  private stopBackgroundPull(): void {
    if (this.backgroundTimer === null) return
    window.clearInterval(this.backgroundTimer)
    this.backgroundTimer = null
  }

  reconnectNow(): void {
    this.client.reconnectNow()
  }

  isLive(): boolean {
    return this.client.isLive()
  }

  /// Socket open *and* welcomed. Resuming a file transfer must wait for this:
  /// a request sent between OPEN and the welcome is refused and closes the
  /// session, which the page treats as final.
  isSessionLive(): boolean {
    return this.client.isSessionLive()
  }

  /// Changes whenever a reconnect/host restart hands us a new welcomed
  /// session. File transfers use it to notice that their host-assigned upload
  /// id is gone and re-offer from the confirmed offset instead of streaming
  /// into a dead slot.
  sessionEpoch(): number {
    return this.client.sessionEpoch()
  }

  /// The "host:port" this connection is pointed at. Resume bookkeeping keys
  /// its offsets by the target so two hosts never share one.
  targetAddress(): string {
    return this.target
  }

  /// The host's version from its welcome, shown in the copied diagnostics.
  hostVersion(): string {
    return this.lastWelcome?.version ?? ''
  }

  /// True when the current host's clipboard backend can publish `text/html`
  /// (`welcome.clipboard_html`). Callers gate the `html` field on this; an
  /// older host would ignore it, and 0.12.335+ hosts announce it.
  clipboardHtmlCapable(): boolean {
    return this.lastWelcome?.clipboard_html === true
  }

  requestLogTail(lines = 500) {
    return this.client.requestLogTail(lines)
  }

  requestLogInfo() {
    return this.client.requestLogInfo()
  }

  setHostLoggingEnabled(enabled: boolean): void {
    if (!this.client.isLive()) return
    this.client.setLoggingEnabled(enabled)
  }

  /// One local-clipboard read. `force` is the tab-switch path: send the
  /// current value even when this session already saw it, because the point
  /// of selecting a session is that it receives the clipboard as it is now.
  ///
  /// Only the foreground session polls. Previously every live tab watched the
  /// same OS clipboard and sent it to its own remote, so a copy made for one
  /// session leaked into all of them.
  private syncLocalClipboard(force: boolean): void {
    if (!this.clipboardEnabled) return
    // `navigator.clipboard` is usually absent inside the Android WebView
    // (`http://host:port` is not a secure context); the shell exposes
    // `MolinkClipboard` instead, which [readLocalClipboardText] prefers.
    if (!localClipboardReadable()) return
    // Browsers require focus (and sometimes a gesture) for clipboard reads.
    // A hidden window would only produce permission errors.
    if (document.visibilityState === 'hidden') return
    if (!this.foreground) return
    if (Date.now() < this.clipboardRetryAt) return
    readLocalClipboardRichText().then((read) => {
      this.clipboardFailures = 0
      this.clipboardRetryAt = 0
      const text = read.text
      // The fragment only goes to a host that announced `clipboard_html`; an
      // older host ignores the field, and spending the bytes on it would make
      // large rich copies slower for no gain.
      const html = this.clipboardHtmlCapable() ? read.html : ''
      // An empty read is not "the clipboard was cleared". Android 10+ can
      // answer with nothing while the app is not the focused one, and
      // forwarding that as a clear would wipe the host's clipboard. Keep the
      // last value and let the next poll try again.
      if (
        text !== '' &&
        (force || text !== this.lastClipboard || html !== this.lastClipboardHtml)
      ) {
        this.lastClipboard = text
        this.lastClipboardHtml = html
        this.client.sendClipboardSync(text, html)
        logDiag('info', 'clipboard.sync', undefined, {
          target: this.target || undefined,
          direction: 'out',
          bytes: new TextEncoder().encode(text).length,
          html_bytes: new TextEncoder().encode(html).length,
          reason: force ? 'switch' : 'change',
        })
      }
    }).catch(() => {
      this.clipboardFailures += 1
      // Do not disable sync until the session reconnects: a temporary
      // permission/focus failure used to stop text clipboard sync for good.
      // Back off to one attempt every five seconds and recover on success.
      if (this.clipboardFailures >= 3) {
        this.clipboardRetryAt = Date.now() + 5000
      }
    })
  }

  private startClipboardSync(): void {
    this.stopClipboardSync()
    if (!this.clipboardEnabled) return
    if (!localClipboardReadable()) return
    this.syncLocalClipboard(false)
    this.clipboardTimer = window.setInterval(
      () => this.syncLocalClipboard(false), 1000)
    // The poll can only compare content, so copying the same text twice looks
    // like no change. A `copy` event proves a new copy happened; read the
    // clipboard once after it, even when the value matches the last one.
    this.clipboardCopyListener = () => {
      window.setTimeout(() => this.syncLocalClipboard(true), 0)
    }
    document.addEventListener('copy', this.clipboardCopyListener, true)
  }

  private stopClipboardSync(): void {
    if (this.clipboardTimer !== null) {
      window.clearInterval(this.clipboardTimer)
      this.clipboardTimer = null
    }
    if (this.clipboardCopyListener !== null) {
      document.removeEventListener('copy', this.clipboardCopyListener, true)
      this.clipboardCopyListener = null
    }
  }

  requestFrame(): void {
    this.client.requestFrame()
  }

  requestKeyframe(): void {
    this.client.requestKeyframe()
  }

  sendInput(payload: Record<string, unknown>): void {
    this.client.sendInput(payload)
  }

  /// Sends several input events in one protocol message. The pointer queue
  /// uses it to keep a drag to one message per frame and to put the press or
  /// release next to the position it belongs to.
  sendInputEvents(events: Record<string, unknown>[]): void {
    this.client.sendInputEvents(events)
  }

  /// Queues the viewer-owned preset. Before the welcome it is held; after it,
  /// rapid clicks are coalesced into one message (well under the one-second
  /// ceiling) so only the final tier rebuilds the encoder.
  setSessionPreset(preset: SessionPresetMessage): void {
    this.pendingPreset = preset
    if (!this.client.isLive()) return
    if (this.presetTimer !== null) {
      window.clearTimeout(this.presetTimer)
      this.presetTimer = null
    }
    // The advanced panel already debounced the change for 300 ms; adding the
    // toolbar's 120 ms coalescing on top would double the visible lag.
    if (preset.preset === 'custom') {
      this.flushPreset()
      return
    }
    this.presetTimer = window.setTimeout(() => {
      this.presetTimer = null
      this.flushPreset()
    }, 120)
  }

  private flushPreset(): void {
    if (this.presetTimer !== null) {
      window.clearTimeout(this.presetTimer)
      this.presetTimer = null
    }
    if (!this.pendingPreset || !this.client.isLive()) return
    this.client.setSessionPreset(this.pendingPreset)
  }

  /// Pins the host-global stream codec ("auto" restores the ladder).
  setStreamCodec(value: string): void {
    this.client.setStreamCodec(value)
  }

  setDisplay(index: number): void {
    this.client.setDisplay(index)
  }

  setDisplayMode(width: number, height: number): void {
    this.client.setDisplayMode(width, height)
  }

  /// Clears an application-level error shown in the tab (for example a
  /// rejected display-mode change) without touching the connection.
  dismissError(): void {
    this.sink.onPatch({ error: null, errorCode: null })
  }

  requestClipboard(): void {
    this.client.requestClipboard()
  }

  requestClipboardFiles(): void {
    this.client.requestClipboardFiles()
  }

  /// Audio playback belongs to the connection, not to the view: switching to
  /// another tab unmounts the view, and it used to take the player with it,
  /// so the sound stopped and the toggle came back off. Keeping it here lets a
  /// background tab keep playing.
  startAudio(): void {
    if (this.player === null) {
      const format = this.audioFormat
      if (format === null) return
      const player = createAudioPlayer(format, this.audioVolume)
      this.player = player
    }
    // Always call start(): on an existing player it retries the resume, which
    // is what a click after a policy-suspended context needs.
    void this.player.start()
    this.client.startAudio()
    this.watchAudio()
  }

  stopAudio(): void {
    if (this.audioWatchdog !== null) {
      window.clearInterval(this.audioWatchdog)
      this.audioWatchdog = null
    }
    if (this.player !== null) {
      this.player.stop()
      this.player = null
    }
    this.client.stopAudio()
  }

  /// The host keeps sending audio through a codec switch, but the page's
  /// decoder could take the audio context down with it and the sound stayed
  /// off until the toggle was used twice. Rebuild the player after a few
  /// silent seconds, which is what toggling did by hand.
  private watchAudio(): void {
    if (this.audioWatchdog !== null) return
    this.lastAudioAt = performance.now()
    this.audioWatchdog = window.setInterval(() => {
      if (this.player === null) {
        if (this.audioWatchdog !== null) {
          window.clearInterval(this.audioWatchdog)
          this.audioWatchdog = null
        }
        return
      }
      if (performance.now() - this.lastAudioAt < 3000) return
      const format = this.audioFormat
      if (format === null) return
      this.lastAudioAt = performance.now()
      this.player.stop()
      this.player = createAudioPlayer(format, this.audioVolume)
      void this.player.start()
    }, 1000)
  }

  audioActive(): boolean {
    return this.player?.running ?? false
  }

  getAudioVolume(): number {
    return this.audioVolume
  }

  setAudioVolume(value: number): void {
    this.audioVolume = Math.min(1, Math.max(0, value))
    this.player?.setVolume(this.audioVolume)
  }

  inviteCall(): void {
    this.client.inviteCall()
  }

  hangupCall(): void {
    this.client.hangupCall()
  }

  sendVoice(pcm: Uint8Array): void {
    this.client.sendVoice(pcm)
  }

  setClipboard(text: string, html = ''): void {
    this.client.setClipboard(text, html)
  }

  sendChat(text: string): void {
    this.client.sendChat(text)
  }

  requestChatHistory(): void {
    this.client.requestChatHistory()
  }

  sendFileAction(
    action: string,
    extra: Record<string, unknown> = {},
  ): void {
    this.client.sendFileAction(action, extra)
  }

  sendFileChunk(id: number, offset: number, data: Uint8Array): void {
    this.client.sendFileChunk(id, offset, data)
  }

  /// Reply to a virtual-file range fetch (packet type 0x17).
  sendClipboardRange(
    id: number,
    error: number,
    offset: number,
    data: Uint8Array,
  ): void {
    this.client.sendClipboardRange(id, error, offset, data)
  }

  sendClientLog(text: string): void {
    this.client.sendClientLog(text)
  }
}
