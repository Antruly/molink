import {
  FrameFlag,
  PacketFlag,
  PacketType,
  ProtocolError,
  PROTOCOL_VERSION,
  Codec,
  codecBytesPerPixel,
  decodePacket,
  encodePacket,
  isDeflatedCodec,
  parseFramePayload,
  type Frame,
} from './protocol'
import { formatHost } from './net'
import { clipboardReceiptOf } from './clipboard-receipt'
import { opusDecodingAvailable } from './audio'
import { readProtocolWindow } from './protocol-window'
import {
  assessP2pVideo,
  kBackpressureGapFreshMs,
} from './p2p-video-health'
import { logDiag } from './diag-log'
import { noteFrameAge } from './frame-age'
import { noteCursorPosition } from './cursor-position-probe'
import {
  isWireFrameHeartbeat,
  kNeverPainted,
  noteEmptyWireFrame,
  tilesHoldStream,
} from './stream-tiles'
import {
  TERM_FRAME_OUTPUT,
  decodeControl,
  decodeTerminalBody,
  encodeTerminalInputBody,
  isTerminalMessageType,
  type TerminalControl,
} from './terminal'
import { isInputErrorCode, redactDiagnosticText } from './input-errors'
import { isIcePathFailure } from './session-close'
import { shouldForceMissingStreamRequest } from './stream-recovery'
import { H264StreamDecoder, h264StreamSupported } from './h264-stream'
import { inflateTile, tileDeflateCapable } from './tile-deflate'
import {
  VpxStreamDecoder,
  kCodecProbeRetryDelayMs,
  parseForcedCodec,
  probeStreamCodec,
  probeWithRetry,
  type CodecProbeOutcome,
  type StreamCodec,
  type VpxCodec,
} from './vpx-stream'
import { WtTransport, fingerprintBytes, webTransportSupported } from './webtransport'
import type {
  PresetActual,
  PresetApplied,
  SessionPresetMessage,
} from './session-presets'
import {
  forgetSession,
  rememberSession,
  sessionTokenFor,
} from './session-store'
import {
  channelsForIntent,
  normalizeSessionIntent,
  type SessionIntent,
} from './session-intent'
import { shellSession } from './shell-session'
import { ConnectWatchdog, watchdogMessage } from './connect-watchdog'
import { retryDelayMs } from './connect-retry'
import { isSameOriginTarget } from './same-origin'
import {
  ViewerStateTracker,
  kHeartbeatTimeoutMs,
  kNoNewFrameWaitMs,
  kSlowFrameWatermarkMs,
  type DisconnectReason,
  type ViewerState,
  type ViewerWaitingReason,
} from './viewer-state'
import { ViewerTimers, releaseDecoders } from './viewer-resources'

export type ClientPhase = 'idle' | 'connecting' | 'live' | 'error' | 'disconnected'

export interface DisplayInfo {
  index: number
  name: string
  x: number
  y: number
  width: number
  height: number
  /// Capture pixels per input unit: 1.0 on an unscaled desktop, 1.25/1.5/2.0
  /// on fractional-scale Wayland and Retina macOS.
  scale?: number
  primary?: boolean
}

/// Reply to `logs action=info` and `logs action=tail` from the host.
export interface HostLogInfo {
  enabled: boolean
  directory: string
  retentionDays: number
  currentBytes: number
  file: string
}

export interface HostLogTail {
  tail: string
  size: number
  lines: number
}

export interface Welcome {
  session: string
  session_id: number
  protocol: number
  service: string
  version: string
  /** Wire protocol: websocket | quic | udp | tcp. */
  transport: string
  /** How the bytes reach the host: direct | p2p | relay. Older cores omit
   *  it; callers fall back to transport (relay is the only legacy mixed-in
   *  value). */
  transport_path?: string
  displays?: DisplayInfo[]
  display_index?: number
  tiles: {
    codec: string
    /** Active quality preset: smooth | balanced | quality. */
    quality?: string
    screen_w: number
    screen_h: number
    tile_w: number
    tile_h: number
    synthetic: boolean
    backend?: string
    /** The host pointer is part of the picture (Wayland portal); hide ours. */
    embedded_cursor?: boolean
    /** The host reports its pointer at all. Off by default: use our own. */
    remote_cursor?: boolean
    /** The capture backend implements set_display_mode. */
    can_set_display_mode?: boolean
  }
  /** Reconnect credential; reused instead of spending another code use. */
  session_token?: string
  /** Why the host's capture is not the native backend, in its own words
   *  (`--no-capture`, a missing screen-recording grant, a portal refusal).
   *  Absent when capture is native; the host reports it for the status card. */
  capture_note?: string
  /** The host accepts per-second viewer health reports. */
  viewer_stats?: boolean
  /** The host understands painted-frame acknowledgements (`viewer-frames`). */
  frame_ack?: boolean
  /** The host resolves the "auto" quality preset itself. */
  auto_quality?: boolean
  /** Current toolbar slider values (qp 0 = preset, bitrate_kbps 0 = preset). */
  stream?: {
    qp?: number
    bitrate_kbps?: number
    rate_mode?: string
    format?: string
    format_custom?: boolean
    fps?: number
  }
  /** Stream codecs this host can encode right now. */
  stream_codecs?: string[]
  /**
   * Codecs this viewer advertised in hello that the host cannot encode at
   * all, in preference order (av1, vp9, vp8, h264). Names the downgrade
   * instead of leaving the shorter toolbar to be read as a viewer failure.
   */
  codecs_refused?: string[]
  /** The host's global stream codec preference (auto/av1/h264/vp9/vp8). */
  codec_preference?: string
  /** False when the pinned codec cannot run here (missing encoder or an
   *  undecodable codec); the picture stays on tiles and the UI says why. */
  codec_available?: boolean
  /** The host can offer a WebRTC video track (Phase 4). */
  webrtc?: boolean
  /** The host accepts a WebTransport session on its own port (Phase 5). */
  webtransport?: { port: number; sha256: string }
  /** ICE servers to use for that connection, as "stun:host:port". */
  ice_servers?: string[]
  /** The host drives the frame clock for a client that asked for video_push:
   *  frames arrive on their own and the pull loop stops. */
  video_push?: boolean
  /** e2e: direct TLS to the host; relay: directory WSS only; none: plain. */
  security?: 'e2e' | 'relay' | 'none' | string
  /** Host certificate fingerprint advertised for pinning. */
  tls_fingerprint?: string
  input?: boolean
  input_backend?: string
  /** The host's input backend can inject relative motion, so a locked pointer
   *  (`k: "rel"`) reaches a real pointer on its side. Wayland portal cannot
   *  and answers false; older hosts omit the field. */
  input_relative?: boolean
  clipboard?: boolean
  clipboard_backend?: string
  /** The host's clipboard backend can publish `text/html`, so a `clipboard`
   *  set and `clipboard-sync` may carry the fragment as well as the text. */
  clipboard_html?: boolean
  /** The host can delay file rendering: send descriptors, fetch on paste. */
  clipboard_lazy?: boolean
  /** The host serves `clipboard-pull` range requests (clipboard-sync.files). */
  clipboard_pull?: boolean
  /** The host's clipboard belongs to an inner RDP session. */
  clipboard_nested_rdp?: boolean
  /** Maximum files in one delayed offer (host default 8). */
  clipboard_lazy_files?: number
  /** Maximum total bytes in one delayed offer (host default 2 GiB). */
  clipboard_lazy_bytes?: number
  /**
   * Negotiated virtual-file streaming: true only when this viewer advertised
   * `clipboard_stream` and the host can serve range reads. Pasting then
   * writes straight into the destination folder; nothing is staged.
   */
  clipboard_stream?: boolean
  audio?: boolean
  /** Which backend records loopback (pulse, pipewire, wasapi...), matching
   *  `/healthz`'s `services.audio`. Present only when `audio` is true; older
   *  hosts omit the field. */
  audio_backend?: string
  /** The host audio quality profile (high/balanced/low), the same value the
   *  settings page and stats card show. Present only when `audio` is true;
   *  older hosts omit the field. */
  audio_quality?: string
  /** Why the host has no loopback audio (no sound server, no default output).
   *  Present only when the host itself lacks a backend and `audio` is false;
   *  the same string `/healthz` reports as `services.audio_note`. */
  audio_note?: string
  audio_format?: {
    sample_rate: number
    /// The current name for the sample rate. Older hosts only send
    /// sample_rate; a client that sees neither falls back to 48 kHz.
    rate?: number
    channels: number
    bits: number
    /// "pcm" or "opus". Absent on hosts that predate Opus and therefore means
    /// PCM. The page picks its player from this field.
    codec?: string
  }
  call?: boolean
  device_name?: string
  device_id?: string
  /// The channel set this session actually carries, one boolean per channel
  /// name (docs/protocol.md §4.1.3). `channels.terminal` false means terminal
  /// control and 0x1a bytes would be refused: a host with the remote terminal
  /// switched off says so here instead of failing the first `term-open`.
  /// Absent on hosts older than the channel negotiation.
  channels?: Record<string, boolean>
  /// True when `channels` echoes a list this viewer declared rather than the
  /// legacy default that carries every host channel.
  channels_declared?: boolean
}

export interface CursorShape {
  serial: number
  w: number
  h: number
  hotspotX: number
  hotspotY: number
  rgba: Uint8Array
}

export interface CursorPosition {
  x: number
  y: number
  visible: boolean
}

export interface ChatMessage {
  id: number
  from: 'remote' | 'host' | string
  /** Machine name reported by the sender (or its peer address). */
  senderName?: string
  /** Device ID of the sender, when it has one. */
  senderId?: string
  /** Host-side session id that posted it; 0 for the person at the machine. */
  senderSession?: number
  text: string
  ts: number
}

export interface FileEntry {
  name: string
  dir: boolean
  size: number
  mtime: number
  /// Dot file, or a Windows hidden/system entry.
  hidden?: boolean
  /// Symlink, junction or Windows reparse point.
  link?: boolean
  /// Absolute path on a volume-list row (the roots view).
  path?: string
  /// "fixed" / "removable" / "network" / "cdrom" / "ram" / "home" / "unknown".
  kind?: string
  /// The entry name was readable but its metadata was not.
  error?: string
  /// True on a volume-list row.
  root?: boolean
}

/// One file on the host's Explorer clipboard (CF_HDROP).
export interface ClipboardFileEntry {
  name: string
  /// Present only when the host peer is on the same machine (its own page or
  /// shell). A remote viewer receives ids through `clipboard-sync.files`
  /// instead, because a host absolute path leaks the user and directory names.
  path?: string
  size: number
  /// A copied directory. The page does not offer it as a lazy file.
  is_dir?: boolean
  /// Selection-relative path for a file inside a copied folder.
  rel?: string
}

/// One file announced in `clipboard-sync.files`. `id` is the host's
/// session-scoped handle for a `clipboard-pull`; `path` is only present for
/// the browser fallback and is never needed by the pull path.
export interface ClipboardPullFile {
  id: number
  name: string
  size: number
  path?: string
  /// A directory the host copied (empty or not). It has no bytes.
  is_dir?: boolean
  /// Selection-relative path (`sub/dir/file`); absent means `name`.
  rel?: string
}

/// The `clipboard-sync.image` hint: one entry of `files` is a PNG image, not
/// a real file. `id` points at that entry; `hash` lets the receiver skip an
/// unchanged image; `text` is the text copied with it (Word and similar), so
/// both formats can be applied together.
export interface ClipboardSyncImage {
  id: number
  name: string
  size: number
  hash?: string
  text?: string
}

export interface FileMessage {
  action: string
  ok?: boolean
  /// Present on the synthetic file event built from an `error` frame, so the
  /// transfer panel can tell an old host's `bad_file_action` apart from a
  /// genuine failure.
  code?: string
  id?: number
  name?: string
  size?: number
  dir?: string
  path?: string
  root?: string
  /// Parent folder from a `listing`; empty means the host is showing its
  /// volume/root list.
  parent?: string
  /// Volumes the host can open; present on every `listing`.
  roots?: Array<{ name: string; path: string; kind: string }>
  /// The host stopped at its entry cap.
  truncated?: boolean
  chunk?: number
  /// Opaque viewer token from an upload `offer`, echoed on `accept` by newer
  /// hosts so a late answer to a cancelled offer cannot complete another one.
  request?: string
  /// Upload pacing: the host's contiguous byte count, on `file-ack`
  /// (confirmed) and `file-nack` (how far it got before the gap). On an
  /// `accept` it is the additive resume point the host can continue from.
  received?: number
  /// On `accept`: how many bytes the host already holds for this upload and
  /// will not ask the viewer to send again. Absent on an older host (0).
  offset?: number
  /// The host's write sandbox refused the path. `root` is the first allowed
  /// root and `allowed_roots` lists all of them, so the page can say what the
  /// limit is. Only present on a `forbidden_path` action.
  allowed_roots?: string[]
  count?: number
  entries?: FileEntry[]
  message?: string
  /// Delayed clipboard: index/tag of the file the host is asking for, and
  /// where it should be stored. The tag is echoed back on the upload offer so
  /// a stale upload cannot complete a newer offer.
  index?: number
  tag?: number
  dest?: string
  /// Virtual-file stream: the offer reply says `stream: true`, and a `fetch`
  /// names a byte range of one offered file. `id` is the host's range id.
  stream?: boolean
  length?: number
  /// The host rejected a delayed offer because its clipboard belongs to an
  /// inner RDP session; upload the files instead.
  compat?: boolean
  files?: { name: string; size: number }[]
  paths?: string[]
}

export type SessionEvent =
  | { kind: 'chat'; message: ChatMessage }
  | { kind: 'chat-history'; messages: ChatMessage[] }
  | { kind: 'file'; message: FileMessage }
  | { kind: 'file-chunk'; id: number; offset: number; data: Uint8Array }
  | { kind: 'clipboard-files'; files: ClipboardFileEntry[] }
  /// The host applied this viewer's local copy (`clipboard` action=applied,
  /// only to a viewer that declared `clipboard.ack`). `htmlBytes` is 0 when
  /// the fragment was dropped, and `htmlDropped` then names the cap that cost
  /// the formatting (`too_large` / `no_rich_text`).
  | {
      kind: 'clipboard-applied'
      textBytes: number
      htmlBytes: number
      htmlDropped: string
    }
  /// The host announced files that can be pulled by id (clipboard-sync.files).
  /// `omitted` counts files the host left out of the capped list.
  | {
      kind: 'clipboard-pull-files'
      files: ClipboardPullFile[]
      omitted?: number
      /// Present when the host split the selection across messages.
      batch?: string
      batchIndex?: number
      batchCount?: number
      /// Set when one of `files` is a clipboard image; its bytes are pulled
      /// and written to the image clipboard instead of the file clipboard.
      image?: ClipboardSyncImage
    }
  /// One range reply for a clipboard-pull (packet type 0x18).
  | {
      kind: 'clipboard-pull-chunk'
      id: number
      status: number
      offset: number
      data: Uint8Array
    }
  | { kind: 'audio'; data: Uint8Array }
  /// The host's silence gate just reopened (or the audio format changed):
  /// flush scheduled silence and reset the jitter buffer. `rate`/`channels`
  /// are absent on the packet-flag path.
  | {
      kind: 'audio-resume'
      rate?: number
      channels?: number
      codec?: string
      /// The host's quality profile for this stretch (high/balanced/low);
      /// absent on hosts that predate the field.
      quality?: string
    }
  | {
      kind: 'call'
      action: string
      hostMicrophone?: boolean
      startedMs?: number
      message?: string
    }
  | { kind: 'voice'; data: Uint8Array }
  /// Terminal bytes on the session connection (packet type 0x1a). `seq` is the
  /// number of bytes the host had already written to this terminal before the
  /// chunk, so the same dedupe/replay rule as `/ws/terminal` applies.
  | { kind: 'terminal-data'; id: number; seq: number; data: Uint8Array }
  /// A `term-*` control message (or an `error` that names a terminal) from the
  /// session connection. Same shapes as the terminal endpoint.
  | { kind: 'terminal-control'; message: TerminalControl }
  /// A short-lived, non-fatal message for the view (for example one input
  /// event the host rejected). It must not change the session phase.
  | { kind: 'notice'; message: string }

export type SessionEventListener = (event: SessionEvent) => void

export interface ClientHandlers {
  onPhase: (phase: ClientPhase, detail?: string) => void
  onWelcome: (welcome: Welcome) => void
  /// `bitmaps` is set for whole-screen stream frames the client already
  /// decoded -- JPEG through the browser's native image decoder, H.264 through
  /// WebCodecs. The sink blits them instead of expanding pixels.
  onFrame: (
    frame: Frame,
    byteLength: number,
    bitmaps?: (ImageBitmap | VideoFrame)[],
  ) => void
  onLatency: (ms: number) => void
  onError: (message: string, code?: string) => void
  /// Live path/protocol changes, e.g. relay switching to ICE. `mode` is the
  /// legacy "relay"/"p2p" flag; `path` and `protocol` are the two axes the UI
  /// labels separately.
  onTransport?: (mode: string, path?: string, protocol?: string) => void
  /// The local core's relay endpoint accepted this side and is waiting for
  /// the host to join the same relay session.
  onRelayProgress?: (stage: string) => void
  /**
   * The client core decoded AV1 (wire and decoded byte counts). `fullFrame`
   * means the stream carries only AV1, without a tile image underneath.
   * `wireRate` is the average number of bytes the host actually sent over the
   * network during the last stat window, which is what the user pays for.
   */
  onCodec?: (info: {
    wireBytes: number
    decodedBytes: number
    fullFrame: boolean
    wireRate: number
  }) => void
  /// The host is sending its low-delay H.264 stream for this session. Fired
  /// once per connection so the UI can name the path instead of guessing.
  onStreamVideo?: (codec: string) => void
  /// A tile <-> video encoding epoch started (stream_epoch_id changed). The
  /// host begins every epoch with a keyframe, so the view may drop the old
  /// tile image and video reference queue here.
  onStreamEpoch?: (epoch: number, mode: 'tiles' | 'video') => void
  /// Stream codecs the host can encode *and* this page can decode: what the
  /// session toolbar may offer.
  onCodecOptions?: (options: string[]) => void
  /// Codecs this viewer offered in hello that the host has no encoder for,
  /// in preference order. The UI names the downgrade instead of leaving a
  /// shorter encoder menu to be read as a viewer failure.
  onCodecRefusals?: (codecs: string[]) => void
  /// The host's global stream codec preference changed (another tab, or this
  /// one echoing back).
  onCodecPreference?: (value: string) => void
  /// Whether the host's pinned encoder can actually run for this session. An
  /// explicit codec this host cannot encode (or this page cannot decode)
  /// stays on tiles; the UI names it instead of silently substituting one.
  onCodecStatus?: (available: boolean, codec: string) => void
  /// The host applied a viewer-owned `session-preset` and reports the actual
  /// rate/codec/chroma. The reply never changes the viewer's selection.
  onSessionPresetApplied?: (applied: PresetApplied) => void
  onCursor: (shape: CursorShape) => void
  onCursorPosition: (position: CursorPosition) => void
  /// Remote clipboard text, plus the `text/html` fragment when the host's
  /// clipboard published one next to it.
  onClipboard: (text: string, html?: string) => void
  onSessionEvent?: (event: SessionEvent) => void
  /**
   * The host is capturing a different display, or the display layout changed
   * (hotplug/resize/rotate). `displays` is present on a layout change and
   * carries the complete re-indexed list.
   */
  onDisplay?: (index: number, displays?: DisplayInfo[]) => void
  onAccessRequested?: (id: number) => void
  /**
   * Host capture rate and encoder build time, once per second. The frame-rate
   * controller uses the build time to detect a CPU-bound encoder. `state` is
   * the host's own liveness verdict (`live` / `idle` / `paused` / `stalled` /
   * `unknown`), the same one `/api/stats` prints; cores before 0.12.325 omit
   * it, so a missing value means "the host cannot say", not "healthy".
   */
  onCaptureStats?: (info: {
    fps: number
    buildMs: number
    state?: string
    active?: boolean
  }) => void
  /** Every FRAME packet, including empty "nothing changed" responses. */
  onWireFrame?: () => void
  /** A live WebRTC video track arrived; the sink paints it into the session
   *  buffer and every existing render/input path keeps working. */
  onRemoteVideo?: (video: HTMLVideoElement) => void
  /** The path the picture actually takes changed: "webrtc" while the track is
   *  live, null when it is gone. The header badge shows it. */
  onVideoPath?: (path: string | null) => void
  /// The central viewer state (connecting / connected.waiting|playing /
  /// disconnected(reason)). `onPhase` keeps its historical values for the
  /// store; this carries the waiting/watermark/disconnect-reason detail.
  onViewerState?: (state: ViewerState) => void
  /// A frame was dropped because it was stale or overtaken by a newer one.
  onFrameDropped?: () => void
  /** All quick retries failed; the next automatic attempt is at `atMs`. */
  onRetryScheduled?: (atMs: number) => void
}

interface ControlMessage {
  type?: string
  value?: string
  id?: number
  code?: string
  /// Which subsystem an `error` frame belongs to (the host sets "input" for
  /// a `not_implemented` input backend).
  what?: string
  message?: string
  session?: string
  serial?: number
  w?: number
  h?: number
  hotspotX?: number
  hotspotY?: number
  rgba?: string
  x?: number
  y?: number
  visible?: boolean
  text?: string
  /// `text/html` fragment that travels with `text` on `clipboard` and
  /// `clipboard-sync`. Present only when the host's clipboard published it.
  html?: string
  /// `clipboard` action=applied receipt (only to a viewer that declared
  /// `clipboard.ack`): what landed on the host clipboard, in bytes, and the
  /// cap that dropped the fragment when one did.
  text_bytes?: number
  html_bytes?: number
  html_dropped?: string
  mode?: string
  /// Toolbar slider values on a `quality` message: QP (0 = preset), bitrate
  /// ceiling (0 = preset), rate mode (auto | cq | cbr) and pixel format.
  qp?: number
  bitrate_kbps?: number
  rate_mode?: string
  format?: string
  /// Wire protocol in a `transport` message (websocket | quic | udp | tcp).
  protocol?: string
  /// Stage in a `relay-progress` message from the local core.
  stage?: string
  /// Why a `stream-gap` notice was sent (currently "backpressure").
  reason?: string
  /// `display` broadcast after a hotplug/resize/rotate: the complete new
  /// monitor list, plus the size and primary flag of the display now captured.
  displays?: DisplayInfo[]
  primary?: boolean
  width?: number
  height?: number
  /// `codec-status`: whether the pinned encoder can run, and which codec.
  available?: boolean
  codec?: string
  index?: number
  action?: string
  ok?: boolean
  av1?: boolean
  wire?: number
  decoded?: number
  /// Host capture rate and encoder build time in a `capture-stats` message,
  /// plus the liveness verdict it now carries (`live`/`idle`/`paused`/
  /// `stalled`/`unknown`) and whether the capture thread is expected to sample.
  fps?: number
  build_ms?: number
  active?: boolean
  state?: string
  /// `audio` resume marker: the PCM/Opus format of the packet that follows
  /// and, on 0.12.483+, the host quality profile it was encoded at.
  rate?: number
  channels?: number
  quality?: string
  /// `session-preset` reply: the host acknowledged and reports the actual
  /// encoder values. `preset` is informational only.
  applied?: boolean
  preset?: string
  actual?: PresetActual
  /// Emitted with a codec stat: the stream is AV1-only, not AV1 patches.
  full?: boolean
  /// Bytes per second the host sent over the network in the last window.
  wire_rate?: number
  from?: string
  ts?: number
  /// stream_epoch_id of a `stream-epoch` message; `mode` says which path the
  /// new epoch uses.
  epoch?: number
  name?: string
  size?: number
  dir?: string
  path?: string
  root?: string
  chunk?: number
  entries?: FileEntry[]
  messages?: ChatMessage[]
  sender_name?: string
  sender_id?: string
  sender_session?: number
  /// `clipboard` action=files sends paths; `clipboard-sync` sends ids.
  files?: (ClipboardFileEntry | ClipboardPullFile)[]
  /// `clipboard-sync`: files the host left out of its capped id list.
  omitted?: number
  /// `clipboard-sync`: when a selection is split, all pieces share `batch`
  /// and carry their index (0-based) and the piece count.
  batch?: string
  batch_index?: number
  batch_count?: number
  host_microphone?: boolean
  started_ms?: number
}

/// The wire uses snake_case for the chat sender; the UI works in camelCase.
interface RawChatMessage extends ChatMessage {
  sender_name?: string
  sender_id?: string
  sender_session?: number
}

function toChatMessage(raw: RawChatMessage): ChatMessage {
  return {
    id: raw.id ?? 0,
    from: raw.from ?? 'remote',
    senderName: raw.senderName ?? raw.sender_name,
    senderId: raw.senderId ?? raw.sender_id,
    senderSession: raw.senderSession ?? raw.sender_session,
    text: raw.text ?? '',
    ts: raw.ts ?? 0,
  }
}

function decodeBase64(text: string): Uint8Array | null {
  try {
    const binary = atob(text)
    const out = new Uint8Array(binary.length)
    for (let i = 0; i < binary.length; i += 1) {
      out[i] = binary.charCodeAt(i)
    }
    return out
  } catch {
    return null
  }
}

/// The optional `html` half of a clipboard message.
///
/// The host sends it only when the clipboard it read published `text/html`
/// next to the plain text. An empty value means "plain text only", and an
/// over-cap one is dropped the same way rather than being pasted truncated:
/// the text describes the copy completely, the formatting is a bonus.
function clipboardHtmlField(message: { html?: unknown }): string | undefined {
  const value = message.html
  if (typeof value !== 'string' || value === '') return undefined
  const encoder = new TextEncoder()
  if (encoder.encode(value).length > 512 * 1024) return undefined
  return value
}

/// Frame timestamps older than this are ignored when estimating the host clock
/// offset, so a bad estimate or a host clock step recovers within this window.
const kFrameClockWindowMs = 10_000

/// How long a frame request may stay unanswered before the pull loop retries
/// it. ICE/P2P sessions ride UDP, so a request or its reply can be lost; with
/// no retry the session would sit on "waiting for the first frame" forever.
const kFrameRequestTimeoutMs = 1000

/// How often a session without a picture may ask for another keyframe. A large
/// keyframe takes seconds to cross a slow link, so asking faster than that
/// only makes the host encode more of them.
const kKeyframeRecoveryMs = 3000

/// The ICE/P2P handshake rides UDP. If the hello or its welcome is lost the
/// session would never start, so the hello is resent until a welcome arrives.
/// A repeated hello is idempotent on the host (it does not spend another use
/// of the verification code).
const kHelloRetryMs = 2000
const kHelloAttempts = 5


/// One ping every 3 s keeps NAT mappings warm and gives the host a liveness
/// signal. Disconnect is decided by kHeartbeatTimeoutMs (viewer-state.ts):
/// 10 s with no inbound message of any kind. A session that only stops
/// sending pictures is NOT disconnected while heartbeats/control still flow.
const kPingIntervalMs = 3000
/// How often a quiet keyframe-less stream asks for a repair. A session that
/// receives no new pictures stays connected and waiting; this only asks the
/// host for a fresh frame.

/// Asynchronous frames (decompression, stream submission) may be this far
/// behind before newer ones are dropped. The chain used to grow without bound:
/// a viewer that could not inflate a 1080p keyframe kept applying every frame
/// that followed, so latency climbed to seconds and then the picture jumped.
/// A skipped tile frame is repaired by the host's tile clock; a skipped stream
/// frame breaks the reference chain and is answered with a keyframe request.
const kMaxQueuedDecodes = 4

/// A low-delay stream is stateful: every delta must decode on the picture the
/// host encoded it against. Frames normally arrive in capture order, but the
/// P2P upgrade sends deltas over UDP while keyframes stay on the reliable
/// relay, and UDP itself reorders. Hold a frame that arrived with a hole
/// before it for this long so the missing predecessor can catch up; only
/// after that is the reference chain really broken.
const kStreamReorderWaitMs = 120
/// Never hold more than this many frames; a longer hole is a real loss.
const kStreamReorderMax = 6

/// Host session tokens live in session-store.ts, keyed by `host:port` and
/// persisted so a restart can reconnect without spending another verification
/// code. A token is a reconnect credential, not connection state: every
/// connect still builds its own MolinkClient/WebSocket.

/// Allow time for keyframe repair before falling back from a stalled P2P path.
/// Use the same interval before probing video on an otherwise quiet session.
const kStreamKeyframeWaitMs = 6000

/// A tile <-> video switch starts with a keyframe. Until that keyframe (or
/// this grace) passes, a gap is the hand-over, not a path failure.
const kStreamEpochKeyframeGraceMs = 6000

/// One decoded-stream frame held back by the reorder window.
interface PendingStreamFrame {
  frame: Frame
  bytes: number
  tsUs: number
  keyframe: boolean
  accessUnit: Uint8Array
  streamCodecKey: string
}

export class MolinkClient {
  private ws: WebSocket | null = null
  private handlers: Partial<ClientHandlers> = {}
  private pendingFrame = false
  /** The WebTransport session, once it replaced the socket. */
  private wt: WtTransport | null = null
  /** A WebTransport hello is in flight: keep the socket until it answers. */
  private wtPending = false
  /** A WebTransport connect() is in flight; the welcome burst must not start
   *  a second one. The host sends several welcomes while it sets a session
   *  up, and each one used to enter here before the first connect resolved. */
  private wtConnecting = false
  /** The page already fell back from WebTransport; do not try it again. */
  private wtDisabled = false
  /** The WebRTC peer for this session, once the host offered one. */
  private rtc: RTCPeerConnection | null = null
  /** Its data channel: control messages prefer it while it is open. */
  private rtcChannel: RTCDataChannel | null = null
  /** WebCodecs decoder for the host's low-delay H.264 stream. */
  private h264 = new H264StreamDecoder()
  /** This browser can decode the H.264 stream (probed once, before hello). */
  private h264Capable = false
  /** `?codec=vp9` and friends: declared capable without a probe. */
  private forcedStreamCodec: StreamCodec | null = null
  /// The UI has already been told this session is on the H.264 stream.
  private streamCodecNotified = false
  private hostStreamCodecs: string[] = []
  private vp8Capable = false
  private vp9Capable = false
  /// The page decodes AV1 itself through WebCodecs (the proxy forwards it).
  private av1NativeCapable = false
  private vpxDecoders: Partial<Record<VpxCodec, VpxStreamDecoder>> = {}
  /** ICE servers the host advertised for the WebRTC track. */
  private iceServers: string[] = []
  /** The host offered to drive the frame clock for this session. */
  private pushSupported = false
  /// The host said it understands `viewer-frames` in this session's welcome.
  private frameAckSupported = false
  /// Renews the host's foreground lease while this page is visible.
  private foregroundTimer: number | null = null
  /** The clock is on right now: the page is visible and pulling is off. */
  private pushVideo = false
  private foreground = true
  private transportPath = ''
  private lastFrameResponseAt = 0
  private videoProbeAt = 0
  /// No-tiles heartbeat frames received in this session.
  private emptyFrameCount = 0
  /** Re-evaluates the clock whenever the page is shown or hidden. */
  private visibilityListener: (() => void) | null = null
  /// When the unanswered frame request was sent, for the retry timeout.
  private pendingFrameAt = 0
  private latestFrameSeq = -1
  /// Newest painted capture sequence waiting to be acknowledged, and the
  /// throttle timer that sends it. -1 means nothing pending.
  private pendingFrameAck = -1
  private frameAckTimer: number | null = null
  /// Capture sequence this client has received for each 128 px cell. The
  /// host's per-block sequence map is compared with this to name the cells a
  /// lost or skipped frame left behind.
  private cellReceivedSeq = new Map<string, number>()
  private lastSeqRequest = 0
  private lastKeyframeRequest = 0
  /// Latest measured round-trip, reported with the viewer stats.
  private lastRttMs = 0  /// Last keyframe request made because no picture exists yet.
  private lastKeyframeRecovery = 0
  /// Last time a stream-decoder failure was forwarded to the core's log.
  private lastDecoderLog = 0
  /// Last time a tile decompression failure was forwarded (rate limit).
  private lastTileInflateLog = 0
  /// Last time a block-clock map failed to inflate (rate limit). The map is
  /// advisory, so this path logs and skips instead of surfacing an error.
  private lastClockInflateLog = 0
  /// Mean brightness of the last decoded picture, for the black-frame probe.
  private lastFrameLuma = 0
  private lumaCanvas: HTMLCanvasElement | null = null
  /// Bumped when the codec changes: frames queued under an older epoch are
  /// dropped instead of keeping the decoder busy through the switch.
  private tileEpoch = 0
  /// Capture sequence of the last low-delay stream frame, to notice a frame
  /// lost on an unreliable datagram path. -1 before the first one.
  private lastStreamSeq = -1
  /// Stream codec the sequence above belongs to, and whether it has painted
  /// from a keyframe yet.
  private lastStreamCodecKey = ''
  private streamHasImage = false
  /// Stream frames held back because their predecessor has not arrived yet.
  /// Sorted by capture sequence; only the head can be decoded on a drain.
  private streamPending: PendingStreamFrame[] = []
  private streamGapTimer: number | null = null
  /// Bumped whenever a keyframe re-anchors the stream or the chain is given
  /// up. A decode callback from an older chain must not paint or reset state.
  private streamChain = 0
  /// The chain for which a missing-keyframe report already made its
  /// unthrottled request. The first report of each chain bypasses the 300 ms
  /// throttle: a join, a codec switch or a lost keyframe must not have its
  /// repair swallowed by a request sent moments earlier.
  private streamBootKeyframeChain = -1
  /// Capture timestamp of the newest accepted stream picture. A late keyframe
  /// (older timestamp) must not rewind an already newer picture, while a
  /// keyframe after a capture-source swap carries a fresh timestamp even when
  /// its sequence restarted at a lower number.
  private lastStreamTsUs = 0
  /// When this session first asked for a stream keyframe it never received.
  /// Deltas arriving during that wait mean the media path is alive while the
  /// keyframe path is not (see kStreamKeyframeWaitMs).
  private streamKeyframeWaitStarted = 0
  /// Last host `stream-gap` notice (its send queue dropped a frame). A missing
  /// reference explained by local backpressure must not be blamed on the P2P
  /// path; see assessP2pVideo.
  private lastBackpressureGapAt = 0
  /// When the host announced a video epoch whose opening keyframe has not
  /// arrived yet. The switch itself explains the gap, so it must not arm the
  /// relay fallback; the hand-over is expected to finish within
  /// kStreamEpochKeyframeGraceMs.
  private epochKeyframePendingAt = 0
  /// Rate limit for the stream-rejection diagnostic.
  private lastStreamRejectLog = 0
  /// The host's codec preference ("auto", a codec name, or "tiles").
  private preferredCodec = 'auto'
  /// When a stream picture was last painted. A capture-source swap (lock
  /// screen, UAC) restarts the host's encoder and it falls back to tiles for a
  /// few seconds; those tiles are ignored so the picture holds the last frame
  /// instead of flashing tiles and stuttering.
  ///
  /// `kNeverPainted`, not 0: the page clock starts at 0, so a plain 0 read as
  /// "a stream picture painted at page load" and swallowed every tile delta
  /// for the first fifteen seconds of a tiles-only session.
  private lastStreamPaintAt = kNeverPainted
  /// Consecutive decode failures per stream codec, to tell "this WebView
  /// cannot decode it at all" apart from a one-off broken frame.
  private streamDecodeFailures = new Map<VpxCodec, number>()
  /// Stream codecs this session already gave up on.
  private disabledStreamCodecs = new Set<string>()
  /// Last tile-clock-driven refresh request, to keep it to one per second.
  private lastClockRequest = 0
  /// Last capture timestamp applied per 128 px screen cell, in microseconds.
  /// A dropped frame only asks for the tiles no newer frame has covered.
  private tileAppliedAt = new Map<string, number>()
  private pendingTiles = new Map<
    string,
    { x: number; y: number; w: number; h: number; ts: number }
  >()
  private lastConnect: {
    host: string
    port: number
    token: string
    requestAccess: boolean
    /// Directory device ID. When set, the first attempt goes through the
    /// local core's /ws/connect ICE proxy instead of a direct WebSocket.
    targetId: string
    /// Skip ICE and keep the session on the relay.
    forceRelay: boolean
    /// This client's machine name and device ID, sent so a shared chat can
    /// label who typed each message. Empty for a plain browser viewer.
    clientName: string
    clientId: string
    /// Six-digit TOTP when the host has two-factor enabled.
    totp: string
    /// Purpose of this page. Only a desktop page takes video or input.
    intent: SessionIntent
  } | null = null
  /// The purpose that opened this connection. It outlives reconnects so a
  /// files/chat/terminal page never starts pulling the picture again.
  private intent: SessionIntent = 'desktop'
  /// The ICE proxy failed; use the resolved address directly from now on.
  private proxyFailed = false
  /// The same-LAN direct socket failed; use the ICE proxy instead.
  private directFailed = false
  /// The typed-IP local proxy failed; use the host's socket directly.
  private directProxyFailed = false
  /// The current socket was opened through /ws/direct on the local core.
  private usedDirectProxy = false
  /// Last application-level error frame. A policy answer (wrong code, locked
  /// host) must not be mistaken for an ICE failure and retried.
  private lastErrorCode = ''
  private lastErrorMessage = ''
  /// Last time an input error was shown to the user. Rejected key/mouse events
  /// are not session errors, but a broken client could otherwise flood the UI.
  private lastInputNoticeAt = 0
  /// Throttle for the high-rate pointer-move diagnostic entries.
  private lastMoveLogAt = 0
  /// Non-pointer payloads sent since the last input error. A host that
  /// predates the detailed `unknown key code` message still lets the page
  /// name the keys it just sent.
  private recentInputPayloads: string[] = []
  /// Estimated local-minus-host wall-clock difference plus the fastest network
  /// transit, in milliseconds, measured from frame capture timestamps. Frame
  /// freshness must not assume the two machines have synchronized clocks: a
  /// one-second skew used to drop every frame as stale. The pong's `server_ms`
  /// cannot be used for this — the host fills it from a monotonic clock, not
  /// the wall clock.
  private frameClockOffset = 0
  private frameClockSamples: { at: number; offset: number }[] = []
  /// Session token from the last welcome. Reconnecting with it does not spend
  /// another use of the host's temporary verification code.
  private resumeToken = ''
  /// True once the host welcomed the current socket. `isLive()` only says the
  /// transport is open: the host refuses session messages that arrive before
  /// the hello is authenticated, and closes the connection with 1008, which
  /// the page treats as final. Anything that resumes work after a reconnect
  /// must ask this instead.
  private welcomed = false
  /// Bumped every time a fresh socket is welcomed. `welcomed` flips back to
  /// false when a reconnect opens a new socket; work that was in flight on
  /// the previous session (a file upload with host-assigned ids) must notice
  /// this even when the reconnect wins the race and `isSessionLive()` is true
  /// again before its next checkpoint.
  private sessionEpoch_ = 0
  /// One in-flight diagnostics request each; a second request supersedes the
  /// first, which resolves as null instead of hanging.
  private pendingLogTail:
    | ((value: HostLogTail | null) => void)
    | null = null
  private pendingLogInfo:
    | ((value: HostLogInfo | null) => void)
    | null = null
  private logTailTimer: number | null = null
  private logInfoTimer: number | null = null
  /// The target the token belongs to. Forgetting a rejected credential must
  /// delete exactly this host/port entry and no other machine's.
  private resumeHost = ''
  private resumePort = 0
  /// The hello sent on this socket, kept for retries over a lossy ICE path.
  private helloPayload: Record<string, unknown> | null = null
  private helloTimer: number | null = null
  private helloAttempts = 0
  private retryAttempts = 0
  private retryTimer: number | null = null
  private autoRetryTimer: number | null = null
  private refreshTimer: number | null = null
  private pingTimer: number | null = null
  /// Heartbeat watchdog: fires after kHeartbeatTimeoutMs with no inbound
  /// traffic (control, frame, pong or audio) and moves to disconnected.
  private heartbeatTimer: number | null = null
  /// Fires kSlowFrameWatermarkMs after the last real picture frame.
  private watermarkTimer: number | null = null
  /// Fires kNoNewFrameWaitMs after the last real picture frame to move the
  /// connected state from playing to waiting while the host is quiet.
  private waitingTimer: number | null = null
  /// Codec re-probe timers armed by disableStreamCodec().
  private codecReprobeTimers = new Set<number>()
  /// All timers owned by the client (cleared together by cleanup()).
  private readonly timers = new ViewerTimers()
  /// Central viewer state machine.
  private readonly viewer = new ViewerStateTracker()
  /// True while an automatic reconnect after a live-session drop is running
  /// behind the disconnected overlay; the phase stays disconnected until a
  /// welcome arrives.
  private retryingAfterDrop = false
  /// Set by cleanup() so a second teardown is a no-op.
  private cleanedUp = false
  /// WebRTC video elements handed to the page; released on disconnect.
  private remoteVideos: HTMLVideoElement[] = []
  private closedByUser = false
  private hasImage = false
  /// Connect watchdog: a socket that never receives a welcome is reported as
  /// a connect timeout. Once welcomed, no-picture is a waiting state, never
  /// a failure.
  private readonly connectWatchdog = new ConnectWatchdog((kind) => {
    this.failFast(watchdogMessage(kind))
  })
  /// Set by failFast() so the socket close handler does not overwrite the
  /// error with a neutral "idle" phase.
  private failFastReason = ''
  // Decompression is asynchronous; chaining keeps frames applied in order.
  private frameQueue: Promise<void> = Promise.resolve()
  /// Work items currently in that chain (queued or running).
  private frameQueueDepth = 0

  constructor() {
    this.viewer.setOnChange((state) => {
      this.handlers.onViewerState?.(state)
    })
    // One probe, up front: hello goes out on the first connect, and the host
    // only streams H.264 to viewers that asked for it. `?codec=vp9` (or vp8 /
    // av1 / h264) skips the probe for that one codec while debugging, so the
    // host's own choice can be tested without the page's capability check.
    this.forcedStreamCodec = parseForcedCodec(
      typeof window === 'undefined' ? '' : window.location.search,
    )
    if (this.forcedStreamCodec !== null) {
      logDiag('info', 'video.codec', undefined, {
        forced: 1,
        codec: this.forcedStreamCodec,
      })
    }
    if (this.forcedStreamCodec === 'h264') {
      this.setStreamCodecCapable('h264', true)
    } else {
      void probeWithRetry(
        () =>
          h264StreamSupported().then(
            (ok): CodecProbeOutcome =>
              ok
                ? { ok: true }
                : {
                    ok: false,
                    reason: 'h264 isConfigSupported returned false',
                  },
          ),
        {
          onFailure: (attempt, reason) =>
            this.logCodecProbeFailure('h264', attempt, reason),
        },
      ).then((run) => {
        if (run.ok) this.logCodecProbeOk('h264')
        this.setStreamCodecCapable('h264', run.ok)
      })
    }
    // VP8/VP9 are decoded through WebCodecs too; the host only uses them when
    // every viewer says it can. A WebKit that merely accepts the configuration
    // is not enough: several versions fail every frame (see
    // probeStreamCodec), so each flag follows a real decode of a probe
    // keyframe. One failure is retried (kCodecProbeAttempts, 30 s apart)
    // before the codec is considered undecodable for this session.
    for (const codec of ['vp9', 'vp8', 'av1'] as const) {
      if (this.forcedStreamCodec === codec) {
        this.setStreamCodecCapable(codec, true)
        continue
      }
      void probeWithRetry(() => probeStreamCodec(codec), {
        onFailure: (attempt, reason) =>
          this.logCodecProbeFailure(codec, attempt, reason),
      }).then((run) => {
        if (run.ok) this.logCodecProbeOk(codec)
        this.setStreamCodecCapable(codec, run.ok)
      })
    }
  }

  setHandlers(handlers: Partial<ClientHandlers>): void {
    this.handlers = handlers
  }

  connect(host: string, port: number, token: string,
          requestAccess = false, targetId = '', forceRelay = false,
          clientName = '', clientId = '', totp = '',
          intent: SessionIntent = 'desktop'): void {
    this.disconnect()
    this.stopRetryTimers()
    this.closedByUser = false
    this.retryingAfterDrop = false
    this.retryAttempts = 0
    this.proxyFailed = false
    this.directFailed = false
    this.directProxyFailed = false
    this.lastErrorCode = ''
    this.lastErrorMessage = ''
    // A reconnect keeps the purpose of the original page. Only a new connect
    // may change it.
    this.intent = normalizeSessionIntent(intent)
    // Reuse the host session token for this address, even in a fresh tab or
    // after the client process was killed: a single-use code is already spent
    // by the time it reconnects.
    this.resumeHost = host
    this.resumePort = port
    this.resumeToken = sessionTokenFor(host, port)
    this.frameClockOffset = 0
    this.frameClockSamples = []
    this.cellReceivedSeq.clear()
    this.lastSeqRequest = 0
    this.lastConnect = { host, port, token, requestAccess, targetId,
                        forceRelay, clientName, clientId, totp,
                        intent: this.intent }
    this.openSocket()
  }

  /// Drops the resume credential for this target after the host rejected it,
  /// so the next connect falls back to the code or an access request.
  private forgetResumeToken(): void {
    this.resumeToken = ''
    if (this.resumePort > 0) forgetSession(this.resumeHost, this.resumePort)
  }

  /// Manual reconnect from the disconnected overlay.
  reconnectNow(): void {
    if (this.lastConnect === null) return
    logDiag('info', 'ws.reconnect', 'manual reconnect', {
      target: `${this.lastConnect.host}:${this.lastConnect.port}`,
    })
    this.stopRetryTimers()
    this.retryAttempts = 0
    this.closedByUser = false
    this.retryingAfterDrop = false
    this.directProxyFailed = false
    // A manual retry starts clean: a stale policy error would otherwise make
    // the next close look like a rejection even when the code is fine.
    this.lastErrorCode = ''
    this.lastErrorMessage = ''
    this.failFastReason = ''
    this.clearConnectWatchdogs()
    this.viewer.startConnecting(performance.now())
    this.handlers.onPhase?.('connecting')
    this.openSocket()
  }

  private openSocket(): void {
    const args = this.lastConnect
    if (args === null) return
    this.cleanedUp = false
    const {
      host,
      port,
      token,
      requestAccess,
      targetId,
      forceRelay,
      clientName,
      clientId,
    } = args
    this.closedByUser = false
    this.hasImage = false
    this.welcomed = false
    this.transportPath = ''
    this.lastFrameResponseAt = performance.now()
    this.videoProbeAt = 0
    this.emptyFrameCount = 0
    this.stopWatchingVisibility()
    this.pushSupported = false
    this.frameAckSupported = false
    this.pushVideo = false
    this.pendingFrame = false
    this.pendingFrameAt = 0
    this.latestFrameSeq = -1
    this.lastKeyframeRequest = 0
    this.lastKeyframeRecovery = 0
    this.stopHelloRetry()
    this.tileAppliedAt.clear()
    this.pendingTiles.clear()
    this.resetFrameQueue()
    // A reorder timer from the previous socket must not fire into this one.
    this.streamChain += 1
    this.clearStreamGapWait()
    this.streamPending = []
    this.streamHasImage = false
    this.lastStreamSeq = -1
    this.lastStreamTsUs = 0
    this.streamKeyframeWaitStarted = 0
    this.lastBackpressureGapAt = 0
    this.epochKeyframePendingAt = 0

    // Two devices on the same LAN should not pay the ICE signaling round
    // trips: the directory only hands out a private address to requesters
    // behind the same NAT, and a direct socket to it opens in milliseconds.
    // If it fails, the ICE proxy below is the fallback. Cross-NAT peers get the
    // public address (or none), so they still start with ICE.
    // Device-ID sessions always use the local core proxy: it owns the AV1
    // decode capability, and a direct LAN socket would look like a tile-only
    // client to the host, disabling AV1 for every session.
    const preferDirect = false
    // A device-ID connection otherwise starts with ICE through the local core.
    // That core also runs the directory client and owns the UDP socket
    // libjuice needs. If the proxy cannot establish a path, fall back to the
    // direct address the directory returned.
    const useProxy = targetId !== '' &&
        (forceRelay || (!this.proxyFailed && !preferDirect))
    // A page served over HTTPS may only open wss (mixed content). The local
    // core proxy is same-origin, so it follows the page scheme; a direct
    // remote host must be the same host (or the local core) to use wss.
    const securePage =
        typeof window !== 'undefined' && window.location.protocol === 'https:'
    const wsScheme = securePage ? 'wss' : 'ws'
    const directSecure =
        securePage &&
        (host === window.location.hostname || host === '127.0.0.1' ||
         host === 'localhost')
    const proxyUrl =
        `${wsScheme}://${window.location.host}/ws/connect?target=${encodeURIComponent(targetId)}` +
        (forceRelay ? '&relay=only' : '')
    // A typed address also goes through the local core so it can decode AV1
    // patches; if that proxy is unavailable (remote UI, older core) the
    // direct socket below still works, just without AV1.
    // A page served by the host it is connecting to must open /ws/session on
    // its own origin: /ws/direct would ask the host to dial itself, which dies
    // behind NAT without hairpin (and for emulator aliases like 10.0.2.2).
    const sameOrigin = typeof window !== 'undefined' &&
        isSameOriginTarget(window.location.hostname, window.location.port, host,
                           port)
    const useDirectProxy = targetId === '' && !this.directProxyFailed &&
        typeof window !== 'undefined' && window.location.host !== '' &&
        !sameOrigin
    this.usedDirectProxy = useDirectProxy
    const directProxyUrl =
        `${wsScheme}://${window.location.host}/ws/direct?host=${encodeURIComponent(host)}` +
        `&port=${encodeURIComponent(String(port))}`
    const url = useProxy
      ? proxyUrl
      : useDirectProxy
        ? directProxyUrl
        : `${directSecure ? 'wss' : 'ws'}://${formatHost(host)}:${port}/ws/session`
    // Which door this attempt takes. The page-facing URL never carries the
    // code, so it is safe to keep in the local diagnostics buffer.
    const connectMode = useProxy
      ? forceRelay
        ? 'relay'
        : 'proxy'
      : useDirectProxy
        ? 'direct-proxy'
        : 'direct'
    logDiag('info', 'ws.open', undefined, {
      target: `${host}:${port}`,
      mode: connectMode,
      attempt: this.retryAttempts,
    })
    if (!this.retryingAfterDrop) {
      this.viewer.startConnecting(performance.now())
      this.handlers.onPhase?.('connecting')
    }

    let ws: WebSocket
    try {
      ws = new WebSocket(url)
    } catch {
      if (!this.retryingAfterDrop) {
        this.viewer.disconnect('connect_timeout', 'invalid endpoint')
        this.handlers.onPhase?.('disconnected', 'invalid endpoint')
      }
      shellSession.notifyEnded('close')
      return
    }
    ws.binaryType = 'arraybuffer'
    this.ws = ws
    this.armHandshakeWatchdog()

    ws.onopen = () => {
      if (this.ws !== ws) return
      // A persisted session token is a credential in its own right: present
      // it even for a connection that was originally approved without a code,
      // instead of asking the host user to approve the same machine again.
      if ((requestAccess || token === '') && this.resumeToken === '') {
        // No code: ask the host user to approve this session.
        this.sendJson({
          type: 'request-access',
          name: clientName || 'moLink web',
          client: 'molink-web',
          // A no-code session never sends a hello, so the purpose travels
          // with the request: the host must not start capture for a page that
          // only wants files, chat or a terminal.
          intent: this.intent,
          // No hello follows an approved request, so the capabilities the
          // clipboard needs travel here.
          clipboard_stream: true,
          clipboard_pull: true,
          ...(clientId ? { device_id: clientId } : {}),
        })
      } else {
        // Send the code as well: if the host restarted, the resume token is
        // unknown and the code still authenticates in the same round trip.
        const capabilities = this.helloCapabilityFields()
        this.helloPayload = {
          type: 'hello',
          token,
          // Which page opened this session. The host must not capture a
          // picture for a files/chat/terminal tab.
          intent: this.intent,
          // The ability claims in both shapes: `capabilities` is what this
          // version reads, the flat booleans are what hosts before 0.12.67
          // understand. A field in the object wins on this host; older hosts
          // ignore the object as an unknown field.
          ...capabilities.flat,
          capabilities: capabilities.capabilities,
          ...(this.resumeToken ? { session: this.resumeToken } : {}),
          ...(clientName ? { name: clientName } : {}),
          ...(clientId ? { device_id: clientId } : {}),
          client: 'molink-web',
          protocol: PROTOCOL_VERSION,
          // The window this page can read. A host whose range overlaps it
          // carries the session at the highest shared version; a host from
          // before the window existed ignores both fields and reads
          // `protocol` above.
          protocol_min: PROTOCOL_VERSION,
          protocol_max: PROTOCOL_VERSION,
        }
        this.sendHello()
      }
    }

    ws.onmessage = (event: MessageEvent) => {
      if (this.ws !== ws) return
      if (typeof event.data === 'string') {
        this.handleText(event.data)
      } else if (event.data instanceof ArrayBuffer) {
        this.handleBinary(event.data)
      }
    }

    ws.onerror = () => {
      // The close event carries the useful detail; retries are scheduled
      // there so a failed attempt does not flash an error banner.
    }

    ws.onclose = (event: CloseEvent) => {
      // A socket that a stall recovery already replaced must not clear the
      // new one and schedule a second reconnect.
      if (this.ws !== ws) return
      logDiag(
        this.closedByUser ? 'info' : 'warn',
        'ws.close',
        event.reason || undefined,
        {
          target: `${host}:${port}`,
          mode: connectMode,
          code: event.code,
          error: this.lastErrorCode || undefined,
        },
      )
      this.releaseTransportResources()
      this.ws = null
      const wasWelcomed = this.welcomed
      // A closed attempt must not leave the handshake deadline running: the
      // next `openSocket()` arms a fresh one, while the stale timer would
      // otherwise fire 12 seconds after a quick retry that already failed and
      // end a session that was only waiting for the host to come back. A
      // transfer that is waiting for the link then resumes instead of dying
      // on a terminal "host did not answer" banner.
      this.clearConnectWatchdogs()
      // Wrong code / locked host / denied request: the host answered and
      // closed on purpose. Falling back to a direct socket or retrying would
      // just loop; surface the reason so the UI can ask for the code again.
      // The close reason is a second source of truth: over UDP the error
      // frame and the close can race, and the proxy may only deliver the
      // close.
      const closeReason = event.reason ?? ''
      // The hello_required answer already reported the protocol window; the
      // close that follows this page's own rejection must not replace it with
      // a generic "closed (1008)" banner.
      if (this.lastErrorCode === 'protocol_unsupported') {
        this.handlers.onPhase?.('error', 'protocol_unsupported')
        shellSession.notifyEnded('close')
        return
      }
      // The local core refused an outbound session because this machine is a
      // host-only target. Terminal: falling back to the direct socket or the
      // device's own socket would undo the policy the core just applied.
      if (closeReason === 'host_only_mode' ||
          this.lastErrorCode === 'host_only_mode') {
        this.lastErrorCode = 'host_only_mode'
        this.lastErrorMessage = 'host_only_mode'
        logDiag('error', 'session.rejected', 'host_only_mode', {
          target: `${host}:${port}`,
          code: 'host_only_mode',
        })
        this.handlers.onError?.('host_only_mode', 'host_only_mode')
        this.handlers.onPhase?.('error', 'host_only_mode')
        // The local core refused this session outright; it will not come
        // back on its own, so the Android shell can release its foreground
        // service here instead of keeping a dead session alive.
        shellSession.notifyEnded('unauthorized')
        return
      }
      const reasonAuth = /invalid token|unauthorized|locked|too many|banned|access denied/i
          .test(closeReason)
      const policyError = reasonAuth ||
          this.lastErrorCode === 'unauthorized' ||
          this.lastErrorCode === 'invalid_token' ||
          this.lastErrorCode === 'locked' ||
          this.lastErrorCode === 'host_locked' ||
          this.lastErrorCode === 'too_many_attempts' ||
          this.lastErrorCode === 'ip_banned' ||
          this.lastErrorCode === 'access_denied';
      if (policyError) {
        // A credential the host rejected must not be presented forever. Keep
        // the stored token for a lock or a denied request (the code is still
        // valid and the host honours recent tokens), drop it for a bad code.
        if (reasonAuth || this.lastErrorCode === 'unauthorized' ||
            this.lastErrorCode === 'invalid_token' ||
            this.lastErrorCode === 'ip_banned' ||
            this.lastErrorCode === 'too_many_attempts') {
          this.forgetResumeToken()
        } else {
          this.resumeToken = ''
        }
        if (!this.lastErrorMessage && closeReason) {
          this.lastErrorMessage = closeReason
        }
        this.lastErrorCode = this.lastErrorCode || 'unauthorized'
        logDiag(
          'error',
          'session.rejected',
          this.lastErrorMessage || closeReason || this.lastErrorCode,
          { target: `${host}:${port}`, code: this.lastErrorCode },
        )
        // The error frame and the close can race; make sure the UI still
        // learns the machine-readable code when only the close arrived. That
        // code is what turns the banner into a code-entry form.
        this.handlers.onError?.(
          this.lastErrorMessage || closeReason || this.lastErrorCode,
          this.lastErrorCode,
        )
        this.handlers.onPhase?.('error',
                                this.lastErrorMessage || this.lastErrorCode)
        shellSession.notifyEnded('unauthorized')
        return
      }
      // The host marks a dead ICE path with its own close code; the reason
      // text is only a fallback for hosts that predate it.
      if (this.transportPath === 'p2p' &&
          isIcePathFailure(event.code, closeReason) &&
          this.lastConnect?.targetId && !forceRelay && !this.closedByUser) {
        this.lastConnect.forceRelay = true
        this.proxyFailed = false
        this.openSocket()
        return
      }
      if (this.usedDirectProxy && !this.closedByUser) {
        // The local proxy could not reach the host (or is unavailable in this
        // page); fall back to the host's own socket, without AV1.
        logDiag('warn', 'transport.fallback', 'direct proxy failed', {
          target: `${host}:${port}`,
          to: 'direct',
        })
        this.usedDirectProxy = false
        this.directProxyFailed = true
        this.openSocket()
        return
      }
      if (preferDirect && !this.closedByUser) {
        // The same-LAN address did not answer: go through ICE instead.
        logDiag('warn', 'transport.fallback', 'direct path failed', {
          target: `${host}:${port}`,
          to: 'proxy',
        })
        this.directFailed = true
        this.openSocket()
        return
      }
      if (useProxy && !this.closedByUser) {
        // ICE failed or the proxy is unavailable: retry the direct path once.
        this.proxyFailed = true
        if (forceRelay) {
          logDiag('error', 'connect.failed', 'the relay is unavailable', {
            target: `${host}:${port}`,
          })
          this.handlers.onPhase?.('error', 'the relay is unavailable')
          shellSession.notifyEnded('close')
          return
        }
        if (this.directFailed) {
          logDiag('error', 'connect.failed', 'could not reach the device', {
            target: `${host}:${port}`,
          })
          this.handlers.onPhase?.('error', 'could not reach the device')
          shellSession.notifyEnded('close')
          return
        }
        logDiag('warn', 'transport.fallback', 'proxy failed', {
          target: `${host}:${port}`,
          to: 'direct',
        })
        this.openSocket()
        return
      }
      if (this.closedByUser) {
        if (this.failFastReason === '') this.handlers.onPhase?.('idle')
        return
      }
      const reason = event.reason ? `: ${event.reason}` : ''
      const detail = `closed (${event.code})${reason}`
      // 1000/1008 are deliberate closes (host denied access, session ended).
      if (event.code === 1000 || event.code === 1008) {
        // Not a policy answer (those returned above): show the reason
        // category on the disconnected overlay and do not burn retries.
        this.viewer.disconnect('closed', detail)
        this.handlers.onPhase?.('disconnected', detail)
        shellSession.notifyEnded('close')
        return
      }
      if (wasWelcomed) {
        // A live session lost its transport: this is one of the few real
        // disconnect causes. Show it with reason=closed; retries continue in
        // the background while the overlay stays visible until a welcome.
        logDiag('warn', 'viewer.disconnect', detail, {
          target: `${host}:${port}`,
          reason: 'closed',
          code: event.code,
        })
        this.retryingAfterDrop = true
        this.viewer.disconnect('closed', detail)
        this.handlers.onPhase?.('disconnected', detail)
        this.scheduleRetry(event.code, 'closed', detail)
        return
      }
      this.scheduleRetry(
        event.code,
        'connect_timeout',
        `closed (${event.code})${reason}`,
      )
    }
  }

  /// Retries follow a short backoff ladder (immediate, 1s, 2s, 5s, 8s,
  /// 12s) so a host restart or a brief network blip is recovered without the
  /// user doing anything. When the ladder is spent the UI shows the
  /// disconnect, followed by one attempt per minute for as long as the tab
  /// stays open. While retrying after a live-session drop the visible phase
  /// stays `disconnected` until a welcome arrives.
  private scheduleRetry(
    code: number,
    reason: DisconnectReason = 'closed',
    detail = `closed (${code})`,
  ): void {
    const delay = retryDelayMs(this.retryAttempts)
    if (delay !== null) {
      this.retryAttempts += 1
      logDiag('warn', 'ws.retry', undefined, {
        code,
        attempt: this.retryAttempts,
        delayMs: delay,
        reason,
      })
      if (!this.retryingAfterDrop) this.handlers.onPhase?.('connecting')
      this.retryTimer = this.timers.setTimeout(() => {
        this.retryTimer = null
        if (!this.closedByUser) this.openSocket()
      }, delay)
      return
    }
    const deadline = Date.now() + 60000
    logDiag('warn', 'ws.retry', 'quick retries exhausted', {
      code,
      nextMs: 60000,
      reason,
    })
    if (!(this.retryingAfterDrop && this.viewer.state.phase === 'disconnected')) {
      this.viewer.disconnect(reason, detail)
    }
    this.handlers.onPhase?.('disconnected', detail)
    this.handlers.onRetryScheduled?.(deadline)
    // The quick reconnects all failed, so the user is looking at the
    // disconnected overlay. The page keeps retrying once a minute, but the
    // Android shell should not keep a foreground service for a session that
    // is not delivering anything.
    shellSession.notifyEnded('gave_up')
    this.retryingAfterDrop = true
    this.autoRetryTimer = this.timers.setTimeout(() => {
      this.autoRetryTimer = null
      if (this.closedByUser) return
      this.openSocket()
    }, 60000)
  }

  private stopRetryTimers(): void {
    if (this.retryTimer !== null) {
      this.timers.clearTimeout(this.retryTimer)
      this.retryTimer = null
    }
    if (this.autoRetryTimer !== null) {
      this.timers.clearTimeout(this.autoRetryTimer)
      this.autoRetryTimer = null
    }
  }

  /// Fails the current attempt instead of waiting forever. Used by the
  /// handshake watchdog: a socket that never gets a welcome is a connect
  /// timeout (disconnected, reason=connect_timeout), not a picture failure.
  private failFast(detail: string): void {
    this.closedByUser = true
    this.failFastReason = detail
    this.clearConnectWatchdogs()
    this.stopRetryTimers()
    this.releaseTransportResources()
    const ws = this.ws
    this.ws = null
    if (ws !== null) {
      try {
        ws.close(1000, 'connect watchdog')
      } catch {
        // A socket that never opened throws here; nothing left to close.
      }
    }
    logDiag('error', 'connect.failed', detail, {
      target: `${this.lastConnect?.host ?? ''}:${this.lastConnect?.port ?? 0}`,
      reason: 'connect_timeout',
    })
    this.viewer.disconnect('connect_timeout', detail)
    this.handlers.onPhase?.('disconnected', detail)
    shellSession.notifyEnded('close')
  }

  private armHandshakeWatchdog(): void {
    this.connectWatchdog.armHandshake()
  }

  private armFirstFrameWatchdog(): void {
    // A welcome ends the handshake deadline. A desktop session may then wait
    // for its first picture (capture paused, monitor change, slow keyframe):
    // that is connected.waiting, never an error or reconnect.
    this.connectWatchdog.noteWelcome()
  }

  private clearConnectWatchdogs(): void {
    this.connectWatchdog.clear()
  }

  private noteFramePainted(seq = -1): void {
    this.connectWatchdog.noteFrame()
    const now = performance.now()
    this.viewer.notePicture(now)
    this.scheduleWatermarkDeadline(now)
    if (seq >= 0) this.ackPaintedFrame(seq)
  }

  /// Tells the host which capture sequence is on screen. The push clock keeps
  /// at most a few pictures in flight, so this is the only signal that tells
  /// "the link is one frame behind" apart from "this page has a queue of
  /// pictures it has not painted yet". Throttled to ten a second: one message
  /// per painted frame would double the control traffic for no extra
  /// resolution, and the newest sequence always goes out when the window
  /// closes.
  private ackPaintedFrame(seq: number): void {
    if (!this.frameAckSupported) return
    if (seq <= this.pendingFrameAck) return
    this.pendingFrameAck = seq
    if (this.frameAckTimer !== null) return
    this.frameAckTimer = this.timers.setTimeout(() => {
      this.frameAckTimer = null
      const acked = this.pendingFrameAck
      this.pendingFrameAck = -1
      if (acked < 0 || !this.isLive()) return
      this.sendJson({ type: 'viewer-frames', acked })
    }, 100)
  }

  private scheduleWatermarkDeadline(nowMs: number): void {
    this.clearWatermarkTimer()
    const last = this.viewer.lastFrameAt
    if (last === null) return
    const waitDelay = Math.max(0, last + kNoNewFrameWaitMs - nowMs)
    this.waitingTimer = this.timers.setTimeout(() => {
      this.waitingTimer = null
      this.viewer.noteWaiting(performance.now(), 'no-picture')
    }, waitDelay)
    const delay = Math.max(0, last + kSlowFrameWatermarkMs - nowMs)
    this.watermarkTimer = this.timers.setTimeout(() => {
      this.watermarkTimer = null
      this.viewer.noteWatermarkDeadline(performance.now())
    }, delay)
  }

  private clearWatermarkTimer(): void {
    if (this.waitingTimer !== null) {
      this.timers.clearTimeout(this.waitingTimer)
      this.waitingTimer = null
    }
    if (this.watermarkTimer === null) return
    this.timers.clearTimeout(this.watermarkTimer)
    this.watermarkTimer = null
  }

  private startHeartbeatWatchdog(): void {
    this.stopHeartbeatWatchdog()
    this.scheduleHeartbeatCheck()
  }

  private scheduleHeartbeatCheck(): void {
    const now = performance.now()
    const last = this.viewer.lastInboundAt
    const delay =
      last === null
        ? kHeartbeatTimeoutMs
        : Math.max(0, last + kHeartbeatTimeoutMs - now)
    this.heartbeatTimer = this.timers.setTimeout(() => {
      this.heartbeatTimer = null
      if (!this.isLive()) return
      if (this.viewer.heartbeatTimedOut(performance.now())) {
        this.handleHeartbeatTimeout()
        return
      }
      this.scheduleHeartbeatCheck()
    }, Math.max(1, delay))
  }

  private stopHeartbeatWatchdog(): void {
    if (this.heartbeatTimer === null) return
    this.timers.clearTimeout(this.heartbeatTimer)
    this.heartbeatTimer = null
  }

  private handleHeartbeatTimeout(): void {
    if (this.closedByUser || !this.isLive()) return
    const detail = `no inbound traffic for ${Math.round(
      kHeartbeatTimeoutMs / 1000,
    )}s`
    logDiag('warn', 'viewer.disconnect', detail, {
      target: this.lastConnect
        ? `${this.lastConnect.host}:${this.lastConnect.port}`
        : undefined,
      reason: 'heartbeat',
    })
    const ws = this.ws
    const wt = this.wt
    this.ws = null
    this.wt = null
    this.wtPending = false
    if (wt !== null) {
      try {
        wt.close()
      } catch {
        // Already gone.
      }
    }
    this.releaseTransportResources()
    if (ws !== null) {
      try {
        ws.close(4000, 'heartbeat timeout')
      } catch {
        // Already gone.
      }
    }
    this.retryingAfterDrop = true
    this.viewer.disconnect('heartbeat', detail)
    this.handlers.onPhase?.('disconnected', detail)
    this.scheduleRetry(4000, 'heartbeat', detail)
  }

  /// Drops per-socket media state without ending the user's session object.
  private releaseTransportResources(): void {
    this.stopPing()
    this.stopHeartbeatWatchdog()
    this.stopHelloRetry()
    this.stopWatchingVisibility()
    this.clearWatermarkTimer()
    this.clearStreamGapWait()
    if (this.frameAckTimer !== null) {
      this.timers.clearTimeout(this.frameAckTimer)
      this.frameAckTimer = null
    }
    this.pendingFrameAck = -1
    if (this.refreshTimer !== null) {
      this.timers.clearTimeout(this.refreshTimer)
      this.refreshTimer = null
    }
    this.pushSupported = false
    this.frameAckSupported = false
    this.pushVideo = false
    this.resetFrameQueue()
    this.resetStreamSequence()
    this.streamPending = []
    this.streamHasImage = false
    this.lastStreamSeq = -1
    this.lastStreamCodecKey = ''
    this.lastStreamTsUs = 0
    this.lastStreamPaintAt = kNeverPainted
    this.streamKeyframeWaitStarted = 0
    this.epochKeyframePendingAt = 0
    const decoders = [this.h264, ...Object.values(this.vpxDecoders)]
    this.vpxDecoders = {}
    const released = releaseDecoders(decoders)
    if (released.failed > 0) {
      logDiag('warn', 'viewer.decoder-release', 'decoder close failed', {
        closed: released.closed,
        failed: released.failed,
      })
    }
    this.streamCodecNotified = false
    this.closeRtc()
    this.pendingFrame = false
    this.pendingFrameAt = 0
  }

  /// Ends the remote session at the user's request (stop/close/switch device)
  /// through the same idempotent cleanup path as disconnect().
  stopSession(): void {
    this.cleanup('user')
    this.lastConnect = null
  }

  disconnect(): void {
    this.cleanup('disconnect')
  }

  /// Unified teardown: render/decoder/network timers, decoders, canvas/WebRTC
  /// surfaces, stream sequence/epoch state and session caches. Idempotent;
  /// every resource release swallows its own exception so one failure never
  /// leaves the rest running. After cleanup the client can connect again.
  private cleanup(reason: string): void {
    if (this.cleanedUp) return
    this.cleanedUp = true
    this.closedByUser = true
    this.retryingAfterDrop = false
    this.failFastReason = ''
    this.clearConnectWatchdogs()
    this.stopPing()
    this.stopHeartbeatWatchdog()
    this.stopHelloRetry()
    this.stopWatchingVisibility()
    this.clearStreamGapWait()
    this.clearWatermarkTimer()
    const clearedTimers = this.timers.clearAll()
    this.frameAckTimer = null
    this.retryTimer = null
    this.autoRetryTimer = null
    this.refreshTimer = null
    this.pingTimer = null
    this.heartbeatTimer = null
    this.watermarkTimer = null
    this.waitingTimer = null
    this.streamGapTimer = null
    this.logTailTimer = null
    this.logInfoTimer = null
    this.helloTimer = null
    this.foregroundTimer = null
    this.codecReprobeTimers.clear()
    this.pendingFrameAck = -1
    this.pendingFrame = false
    this.pendingFrameAt = 0

    // Pending diagnostics requests resolve immediately instead of waiting out
    // their four-second timers.
    const pendingTail = this.pendingLogTail
    const pendingInfo = this.pendingLogInfo
    this.pendingLogTail = null
    this.pendingLogInfo = null
    pendingTail?.(null)
    pendingInfo?.(null)

    // Frame queue, stream chain and session caches.
    this.resetFrameQueue()
    this.resetStreamSequence()
    this.streamPending = []
    this.streamHasImage = false
    this.lastStreamSeq = -1
    this.lastStreamCodecKey = ''
    this.lastStreamTsUs = 0
    this.lastStreamPaintAt = kNeverPainted
    this.streamKeyframeWaitStarted = 0
    this.lastBackpressureGapAt = 0
    this.epochKeyframePendingAt = 0
    this.streamBootKeyframeChain = -1
    this.lastKeyframeRequest = 0
    this.lastKeyframeRecovery = 0
    this.lastStreamRejectLog = 0
    this.lastFrameLuma = 0
    this.lastFrameResponseAt = 0
    this.videoProbeAt = 0
    this.streamDecodeFailures.clear()
    this.disabledStreamCodecs.clear()
    this.tileAppliedAt.clear()
    this.pendingTiles.clear()
    this.cellReceivedSeq.clear()
    this.frameClockSamples = []
    this.recentInputPayloads = []
    this.iceServers = []
    this.preferredCodec = 'auto'
    this.latestFrameSeq = -1
    this.hasImage = false
    this.emptyFrameCount = 0
    this.streamCodecNotified = false
    this.welcomed = false
    this.helloPayload = null
    this.helloAttempts = 0
    this.pushSupported = false
    this.frameAckSupported = false
    this.pushVideo = false
    this.transportPath = ''

    const decoders = [this.h264, ...Object.values(this.vpxDecoders)]
    this.vpxDecoders = {}
    const released = releaseDecoders(decoders)
    if (this.lumaCanvas !== null) {
      try {
        this.lumaCanvas.width = 0
        this.lumaCanvas.height = 0
      } catch {
        // Canvas already detached.
      }
      this.lumaCanvas = null
    }
    this.closeRtc()

    const wt = this.wt
    this.wt = null
    this.wtPending = false
    this.wtConnecting = false
    if (wt !== null) {
      try {
        wt.close()
      } catch {
        // Already closed.
      }
    }
    const ws = this.ws
    this.ws = null
    if (ws && ws.readyState <= WebSocket.OPEN) {
      try {
        ws.close(1000, reason === 'user' ? 'client closing' : reason)
      } catch {
        // A socket that never opened throws here; nothing left to close.
      }
    }
    this.viewer.idle()
    logDiag('info', 'viewer.cleanup', reason, {
      decoder: released.failed === 0 ? 'released' : 'release_failed',
      decoders: released.closed,
      timers: clearedTimers,
      pendingTimers: this.timers.pendingCount,
      state: 'idle',
    })
  }

  isLive(): boolean {
    if (this.wt !== null && this.wt.isOpen) return true
    return this.ws !== null && this.ws.readyState === WebSocket.OPEN
  }

  /// The socket is open *and* the host has welcomed this session. A resume
  /// that fires on `isLive()` alone can send its first message before the
  /// hello is authenticated; the host answers `unauthorized` and closes with
  /// 1008, and the page treats that code as final, so the work never resumes.
  isSessionLive(): boolean {
    return this.welcomed && this.isLive()
  }

  /// Monotonic counter of welcomed sockets. A value captured before an
  /// operation and compared later tells whether the host session underneath
  /// was replaced (reconnect, host restart) even if the link is live again.
  sessionEpoch(): number {
    return this.sessionEpoch_
  }

  /// Asks the host for its recent diagnostic lines. Resolves null when no
  /// session is live or the host does not answer within four seconds.
  requestLogTail(lines = 500): Promise<HostLogTail | null> {
    if (!this.isLive()) return Promise.resolve(null)
    if (this.pendingLogTail !== null) this.pendingLogTail(null)
    if (this.logTailTimer !== null) {
      this.timers.clearTimeout(this.logTailTimer)
      this.logTailTimer = null
    }
    return new Promise((resolve) => {
      this.pendingLogTail = resolve
      this.logTailTimer = this.timers.setTimeout(() => {
        this.logTailTimer = null
        const pending = this.pendingLogTail
        this.pendingLogTail = null
        pending?.(null)
      }, 4000)
      this.sendJson({ type: 'logs', action: 'tail', lines })
    })
  }

  /// Directory, retention and current size of the host's log.
  requestLogInfo(): Promise<HostLogInfo | null> {
    if (!this.isLive()) return Promise.resolve(null)
    if (this.pendingLogInfo !== null) this.pendingLogInfo(null)
    if (this.logInfoTimer !== null) {
      this.timers.clearTimeout(this.logInfoTimer)
      this.logInfoTimer = null
    }
    return new Promise((resolve) => {
      this.pendingLogInfo = resolve
      this.logInfoTimer = this.timers.setTimeout(() => {
        this.logInfoTimer = null
        const pending = this.pendingLogInfo
        this.pendingLogInfo = null
        pending?.(null)
      }, 4000)
      this.sendJson({ type: 'logs', action: 'info' })
    })
  }

  /// Mirrors this page's recording switch onto the host. Only called from the
  /// settings control, so a viewer never silently re-enables a host the user
  /// switched off.
  setLoggingEnabled(enabled: boolean): void {
    this.sendJson({ type: 'logs', action: enabled ? 'enable' : 'disable' })
  }

  /// Records a frame's capture time so frame ages can be measured on the
  /// host's clock. The host stamps frames with its wall clock, so the client
  /// cannot subtract them from its own `Date.now()` directly. The fastest
  /// frame in the window is the one least delayed by the network, so the
  /// minimum arrival-minus-capture is the best available skew estimate.
  private noteFrameClock(tsUs: number): void {
    if (!Number.isFinite(tsUs) || tsUs <= 0) return
    const now = Date.now()
    const samples = this.frameClockSamples
    samples.push({ at: now, offset: now - tsUs / 1000 })
    const cutoff = now - kFrameClockWindowMs
    let first = 0
    while (first < samples.length && samples[first].at < cutoff) first += 1
    if (first > 0) samples.splice(0, first)
    let offset = samples[0].offset
    for (const sample of samples) {
      if (sample.offset < offset) offset = sample.offset
    }
    this.frameClockOffset = offset
  }

  /// How much longer this frame took than the fastest frame in the window,
  /// in milliseconds. Negative values mean it was faster than the minimum.
  private frameAgeMs(tsUs: number): number {
    return Date.now() - this.frameClockOffset - tsUs / 1000
  }

  /// Sends the hello and keeps resending it until a welcome arrives. The ICE
  /// path is UDP, so either direction can be lost without notice.
  /// `retry` arms the lossy-path retry loop; a capability update is sent once,
  /// since the host has already answered this session.
  private sendHello(retry = true): void {
    if (this.helloPayload === null || !this.isLive()) return
    // The payload is built when the socket opens; the codec probes settle
    // afterwards. Refresh both capability shapes so a re-send after a probe
    // (or after a codec turned out undecodable) reaches the host instead of
    // replaying the snapshot taken at connect time.
    const capabilities = this.helloCapabilityFields()
    this.helloPayload.capabilities = capabilities.capabilities
    Object.assign(this.helloPayload, capabilities.flat)
    this.sendJson(this.helloPayload)
    this.helloAttempts += 1
    if (!retry || this.helloTimer !== null) return
    this.helloTimer = this.timers.setInterval(() => {
      if (this.helloPayload === null || this.helloAttempts >= kHelloAttempts) {
        this.stopHelloRetry()
        return
      }
      this.sendHello()
    }, kHelloRetryMs)
  }

  private stopHelloRetry(): void {
    if (this.helloTimer !== null) {
      this.timers.clearInterval(this.helloTimer)
      this.helloTimer = null
    }
    // Keep the payload: capability probes finish after the welcome, and the
    // host has to hear about a codec this WebView can (or cannot) decode.
    this.helloAttempts = 0
  }

  /// Turns the host clock on for a visible page and off for a hidden one.
  ///
  /// Hiding a tab (or losing focus, which WebKitGTK reports the same way)
  /// used to drop the session to a 1 Hz pull; a pushed session would otherwise
  /// keep receiving full-rate frames for a page nobody is looking at. Turning
  /// the clock off hands the session back to its own slow pull instead.
  setForeground(active: boolean): void {
    this.foreground = active
    this.visibilityListener?.()
  }

  /// Only the desktop page paints remote pixels. A files/chat/terminal page
  /// keeps its own control socket but never asks for a frame or a push clock.
  private get videoPage(): boolean {
    return normalizeSessionIntent(this.intent) === 'desktop'
  }

  /// The hello capabilities as the nested object newer hosts read first, and
  /// as the flat booleans every earlier host understands. One function keeps
  /// the two shapes in step: a decoder probe that settles after connect
  /// refreshes both instead of only the flat names.
  ///
  /// `channels` rides in the object only: a host that predates the channel
  /// vocabulary ignores unknown fields, and this version reads the object
  /// before the flat list, so one shape is enough here.
  private helloCapabilityFields(): {
    capabilities: Record<string, unknown>
    flat: Record<string, boolean>
  } {
    const video = this.videoPage
    const encoder = {
      h264: video && this.h264Capable,
      vp9: video && this.vp9Capable,
      vp8: video && this.vp8Capable,
      webrtc: video && typeof RTCPeerConnection !== 'undefined',
      seq_clock: true,
      tile_deflate: video && tileDeflateCapable(),
      video_push: this.wantsVideoPush(),
      // This page acknowledges painted frames; the host may then hold the
      // push clock to what is actually on screen instead of guessing from a
      // one-second paint-rate sample.
      frame_ack: video,
    }
    return {
      capabilities: {
        video: { ...encoder },
        // `ack` asks the host for one `clipboard` action=applied receipt per
        // local copy, so a paste that lost its formatting can be explained
        // instead of discovered. Older hosts ignore the field; older clients
        // never send it, which is what keeps the receipt off their wire.
        clipboard: { stream: true, pull: true, ack: true },
        // The host answers with PCM unless this is true, so a browser without
        // WebCodecs' AudioDecoder is never sent a bitstream it cannot read.
        audio: { opus: opusDecodingAvailable() },
        // The channels this page actually uses. The host answered an
        // undeclared hello with every channel, which left the clipboard and
        // file gates open for panel-only tabs (§4.1.3).
        channels: channelsForIntent(this.intent),
      },
      flat: {
        h264_stream: encoder.h264,
        vp9_stream: encoder.vp9,
        vp8_stream: encoder.vp8,
        // av1 is injected by the local core proxy, which knows whether dav1d
        // is available; av1_native is this page's own decoder probe.
        av1_native: video && this.av1NativeCapable,
        webrtc: encoder.webrtc,
        seq_clock: encoder.seq_clock,
        tile_deflate: encoder.tile_deflate,
        video_push: encoder.video_push,
        frame_ack: encoder.frame_ack,
        clipboard_stream: true,
        clipboard_pull: true,
        clipboard_ack: true,
        audio_opus: opusDecodingAvailable(),
      },
    }
  }

  private wantsVideoPush(): boolean {
    return this.videoPage && this.foreground &&
      document.visibilityState === 'visible'
  }

  /// The foreground hint is a lease: the host expires it after 15 s. A
  /// visible page renews it while it is being watched, so a crashed or
  /// frozen tab stops being the clipboard target instead of owning it until
  /// it disconnects.
  private startForegroundRenewal(): void {
    this.stopForegroundRenewal()
    this.foregroundTimer = this.timers.setInterval(() => {
      if (!this.pushSupported || !this.pushVideo) {
        this.stopForegroundRenewal()
        return
      }
      if (!this.wantsVideoPush()) {
        this.stopForegroundRenewal()
        return
      }
      this.sendJson({ type: 'video-push', on: true })
    }, 5000)
  }

  private stopForegroundRenewal(): void {
    if (this.foregroundTimer === null) return
    this.timers.clearInterval(this.foregroundTimer)
    this.foregroundTimer = null
  }

  private watchVisibility(): void {
    if (this.visibilityListener === null) {
      const apply = () => {
        this.lastFrameResponseAt = performance.now()
        this.videoProbeAt = 0
        this.streamKeyframeWaitStarted = 0
        const on = this.pushSupported && this.wantsVideoPush()
        if (on === this.pushVideo) return
        this.pushVideo = on
        if (!this.pushSupported) return
        this.sendJson({ type: 'video-push', on })
        if (on) this.startForegroundRenewal()
        else this.stopForegroundRenewal()
      }
      this.visibilityListener = apply
      document.addEventListener('visibilitychange', apply)
    }
    this.visibilityListener()
  }

  private stopWatchingVisibility(): void {
    this.stopForegroundRenewal()
    if (this.visibilityListener === null) return
    document.removeEventListener('visibilitychange', this.visibilityListener)
    this.visibilityListener = null
  }

  /** Asks for one synthetic frame. Returns false while one is in flight. */
  requestFrame(): boolean {
    if (!this.videoPage) return false
    // The host owns the clock for this session: polling would make it send
    // every frame twice.
    if (this.pushVideo) return false
    if (!this.isLive()) return false
    if (this.pendingFrame) {
      if (Date.now() - this.pendingFrameAt < kFrameRequestTimeoutMs) {
        return false
      }
      // Retry the pull. A quiet host is not disconnected: heartbeats keep the
      // link alive and the viewer stays connected.waiting until a frame comes.
    }
    this.pendingFrame = true
    this.pendingFrameAt = Date.now()
    this.sendJson({ type: 'request-frame' })
    return true
  }

  /// Brings up the peer the host offered and answers with our SDP.
  private async acceptRtcOffer(sdp: string): Promise<void> {
    if (sdp === '' || typeof RTCPeerConnection === 'undefined') return
    this.closeRtc()
    const pc = new RTCPeerConnection({
      iceServers: (this.iceServers ?? []).map((url) => ({ urls: url })),
    })
    this.rtc = pc
    pc.onicecandidate = (event) => {
      if (this.rtc !== pc || event.candidate === null) return
      this.sendJson(
        {
          type: 'rtc-ice',
          candidate: event.candidate.candidate,
          mid: event.candidate.sdpMid ?? '',
        },
        true,
      )
    }
    pc.ontrack = (event) => {
      if (this.rtc !== pc) return
      const stream = event.streams[0] ?? new MediaStream([event.track])
      // The sink paints this into the session buffer; a detached element is
      // enough and never fights the canvas for layout.
      const video = document.createElement('video')
      video.autoplay = true
      video.muted = true
      video.playsInline = true
      video.srcObject = stream
      void video.play().catch(() => undefined)
      this.remoteVideos.push(video)
      this.handlers.onRemoteVideo?.(video)
      // The picture no longer travels as MOLK frames: say so, or the header
      // would keep claiming the WebSocket path.
      this.handlers.onVideoPath?.('webrtc')
    }
    pc.ondatachannel = (event) => {
      if (this.rtc !== pc) return
      // The host opens two channels: "molink" for control and "audio" for the
      // realtime audio packets, which are unreliable and therefore kept off
      // the control channel.
      if (event.channel.label === 'file') {
        // File transfers have their own reliable channel, so they never sit
        // in front of control messages.
        event.channel.onmessage = (message: MessageEvent) => {
          if (this.rtc === pc && message.data instanceof ArrayBuffer) {
            this.handleBinary(message.data)
          }
        }
        return
      }
      if (event.channel.label === 'audio') {
        event.channel.onmessage = (message: MessageEvent) => {
          if (this.rtc === pc && message.data instanceof ArrayBuffer) {
            this.handleBinary(message.data)
          }
        }
        return
      }
      this.rtcChannel = event.channel
      event.channel.onmessage = (message: MessageEvent) => {
        if (this.rtc === pc && typeof message.data === 'string') this.handleText(message.data)
      }
      event.channel.onclose = () => {
        if (this.rtcChannel === event.channel) this.rtcChannel = null
      }
    }
    try {
      await pc.setRemoteDescription({ type: 'offer', sdp })
      const answer = await pc.createAnswer()
      await pc.setLocalDescription(answer)
      if (this.rtc === pc) {
        this.sendJson({ type: 'rtc-answer', sdp: answer.sdp ?? '' }, true)
      }
    } catch {
      if (this.rtc === pc) this.closeRtc()
    }
  }

  private closeRtc(): void {
    this.handlers.onVideoPath?.(null)
    if (this.rtcChannel !== null) {
      try {
        this.rtcChannel.close()
      } catch {
        // already closed
      }
      this.rtcChannel = null
    }
    if (this.rtc !== null) {
      try {
        this.rtc.close()
      } catch {
        // already closed
      }
      this.rtc = null
    }
    for (const video of this.remoteVideos) {
      try {
        video.pause()
        video.srcObject = null
        video.removeAttribute('src')
        video.load?.()
      } catch {
        // Detached or already released.
      }
    }
    this.remoteVideos = []
  }

  sendInput(payload: Record<string, unknown>): void {
    this.logInputEvent(payload)
    this.sendJson({ type: 'input', ...payload })
  }

  /// One protocol message carrying a batch of input events (protocol §4.3).
  /// The pointer queue uses this to send a press/release together with its
  /// position, and it bounds a drag to at most one message per frame instead
  /// of one per raw pointer event. The host applies the events in order and
  /// keeps going after a rejected one.
  sendInputEvents(events: Record<string, unknown>[]): void {
    if (events.length === 0) return
    for (const event of events) this.logInputEvent(event)
    this.sendJson({ type: 'input', events })
  }

  /// Records what actually left the page. Without this a `bad_input` reply
  /// cannot be traced back to the key that caused it -- the diagnostic log is
  /// the only console a WebView user can export. Pointer moves arrive at the
  /// frame rate, so only one sample per five seconds is kept; typing is
  /// summarised by length rather than stored verbatim.
  private logInputEvent(payload: Record<string, unknown>): void {
    const kind = typeof payload.k === 'string' ? payload.k : ''
    if (kind === 'move') {
      const now = performance.now()
      if (now - this.lastMoveLogAt >= 5000) {
        this.lastMoveLogAt = now
        logDiag('info', 'input.send', undefined, {
          load: JSON.stringify({ type: 'input', ...payload }),
        })
      }
      return
    }
    const record: Record<string, unknown> = { type: 'input', ...payload }
    if (kind === 'text' && typeof record.text === 'string') {
      record.text = `<${record.text.length} chars>`
    }
    const load = JSON.stringify(record)
    logDiag('info', 'input.send', undefined, { load })
    // Keep the last few events so a legacy `bad_input` reply can still say
    // which codes were in flight.
    this.recentInputPayloads.push(JSON.stringify(payload))
    if (this.recentInputPayloads.length > 12) this.recentInputPayloads.shift()
  }

  /** Asks for the next capture to be a full keyframe (resync after a loss). */
  requestKeyframe(): void {
    if (!this.videoPage) return
    // Route the repair through the local core even if RTC control is open.
    this.sendRelayText({ type: 'request-keyframe' })
  }

  /**
   * Reports what this viewer's own pipeline achieved in the last second: the
   * host uses it to send less detail when the client, not its encoder, is the
   * limit. Ignored by hosts that did not advertise `viewer_stats`.
   */
  sendViewerStats(fps: number, dropped: number, rxRate: number): void {
    if (!this.isLive() || !this.videoPage) return
    this.sendJson({
      type: 'viewer',
      fps: Math.max(0, Math.round(fps)),
      dropped: Math.max(0, Math.round(dropped)),
      rx: Math.max(0, Math.round(rxRate)),
      // The host's QoS uses this together with the paint rate to decide how
      // hard it may squeeze the bitrate.
      rtt: Math.max(0, Math.round(this.lastRttMs)),
    })
  }

  /** Asks the core to change its capture rate (global for this host). */
  setCaptureFps(fps: number): void {
    if (!this.isLive()) return
    this.sendJson({ type: 'capture-fps', fps })
  }

  /**
   * Sends the viewer-owned preset. The host applies it immediately (rebuilding
   * the encoder at the next frame boundary) and replies with the actual
   * values; nothing here follows a host-side default back.
   */
  setSessionPreset(preset: SessionPresetMessage): void {
    if (!this.isLive()) return
    this.sendJson({ ...preset })
  }

  /** Switches the remote capture to another monitor. */
  setDisplay(index: number): void {
    if (!this.isLive()) return
    this.sendJson({ type: 'display', index })
  }

  /** Asks the host driver for a different display mode. */
  setDisplayMode(width: number, height: number): void {
    if (!this.isLive()) return
    this.sendJson({ type: 'display-mode', width, height })
  }

  requestClipboard(): void {
    this.sendJson({ type: 'clipboard', action: 'get' })
  }

  requestClipboardFiles(): void {
    if (!this.isLive()) return
    this.sendJson({ type: 'clipboard', action: 'files' })
  }

  startAudio(): void {
    if (!this.isLive()) return
    this.sendJson({ type: 'audio', action: 'start' })
  }

  stopAudio(): void {
    if (!this.isLive()) return
    this.sendJson({ type: 'audio', action: 'stop' })
  }

  inviteCall(): void {
    if (!this.isLive()) return
    this.sendJson({ type: 'call', action: 'invite' })
  }

  hangupCall(): void {
    if (!this.isLive()) return
    this.sendJson({ type: 'call', action: 'hangup' })
  }

  sendVoice(data: Uint8Array): void {
    if (!this.isLive() || this.ws === null) return
    const packet = encodePacket({
      version: PROTOCOL_VERSION,
      type: PacketType.voice,
      flags: 0,
      session: 0,
      seq: 0,
      tsUs: Date.now() * 1000,
      payload: data,
    })
    this.sendRawPacket(packet)
  }

  /// Terminal control on the session connection: the same JSON shapes
  /// `/ws/terminal` uses (`term-open`, `term-attach`, `term-resize`,
  /// `term-close`). Returns false when this session has no live transport, so
  /// the caller can keep the message queued instead of dropping it.
  sendTerminalControl(message: TerminalControl): boolean {
    if (!this.isLive()) return false
    this.sendJson(message as unknown as Record<string, unknown>)
    return true
  }

  /// Keystrokes or paste bytes for one terminal, as a `terminal_data` packet.
  /// `data` is UTF-8 from xterm's onData; an empty payload is a valid no-op.
  sendTerminalInput(id: number, data: Uint8Array): boolean {
    if (!this.isLive() || !Number.isInteger(id) || id <= 0) return false
    const packet = encodePacket({
      version: PROTOCOL_VERSION,
      type: PacketType.terminalData,
      flags: 0,
      // 0 lets the host use the session this packet arrived on.
      session: 0,
      seq: 0,
      tsUs: Date.now() * 1000,
      payload: encodeTerminalInputBody(id, data),
    })
    this.sendRawPacket(packet)
    return true
  }

  /// `html` is the local copy's `text/html` flavour, when this page could read
  /// it and the host advertised `clipboard_html`. Sending it makes the host
  /// clipboard entry rich, so a rich editor there pastes with formatting;
  /// omitting it keeps the old plain-text behaviour.
  setClipboard(text: string, html = ''): void {
    if (html === '') {
      this.sendJson({ type: 'clipboard', action: 'set', text })
      return
    }
    this.sendJson({ type: 'clipboard', action: 'set', text, html })
  }

  requestChatHistory(): void {
    this.sendJson({ type: 'chat', action: 'history' })
  }

  sendChat(text: string): void {
    if (!this.isLive()) return
    this.sendJson({ type: 'chat', action: 'send', text })
  }

  sendFileAction(
    action: string,
    extra: Record<string, unknown> = {},
  ): void {
    if (!this.isLive()) return
    this.sendJson({ type: 'file', action, ...extra })
  }

  /// Diagnostic line to the core's log (the page has no console).
  sendClientLog(text: string): void {
    if (!this.isLive()) return
    this.sendJson({ type: 'client-log', text })
  }

  sendFileChunk(id: number, offset: number, data: Uint8Array): void {
    // No socket guard here: the session may be on WebTransport, where `ws` is
    // null and the chunk rides the dedicated file stream. sendRawPacket picks
    // the live transport; guarding on `ws` dropped every chunk of a WT session
    // and left the upload stuck at 0 bytes.
    if (!this.isLive()) return
    const payload = new Uint8Array(16 + data.byteLength)
    const view = new DataView(payload.buffer)
    view.setUint32(0, id, true)
    view.setUint32(4, 0, true)
    view.setBigUint64(8, BigInt(offset), true)
    payload.set(data, 16)
    const packet = encodePacket({
      version: PROTOCOL_VERSION,
      type: PacketType.fileData,
      flags: 0,
      session: 0,
      seq: 0,
      tsUs: Date.now() * 1000,
      payload,
    })
    this.sendRawPacket(packet)
  }

  /// Answer one virtual-file range fetch. `error` 0 means `data` holds the
  /// bytes for `[offset, offset+length)`; anything else makes the host's
  /// waiting paste fail immediately.
  sendClipboardRange(
    id: number,
    error: number,
    offset: number,
    data: Uint8Array,
  ): void {
    if (!this.isLive()) return
    const payload = new Uint8Array(16 + data.byteLength)
    const view = new DataView(payload.buffer)
    view.setUint32(0, id >>> 0, true)
    view.setUint32(4, error >>> 0, true)
    view.setBigUint64(8, BigInt(offset), true)
    payload.set(data, 16)
    const packet = encodePacket({
      version: PROTOCOL_VERSION,
      type: PacketType.clipboardRange,
      flags: 0,
      session: 0,
      seq: 0,
      tsUs: Date.now() * 1000,
      payload,
    })
    this.sendRawPacket(packet)
  }

  /** Real-time clipboard update; the core forwards it to other sessions. */
  sendClipboardSync(text: string, html = ''): void {
    if (!this.isLive() || text === '') return
    let hash = 2166136261
    for (let i = 0; i < text.length; i += 1) {
      hash ^= text.charCodeAt(i)
      hash = Math.imul(hash, 16777619)
    }
    const message: Record<string, unknown> = {
      type: 'clipboard-sync',
      text,
      hash: (hash >>> 0).toString(16),
      chain: '',
    }
    // Same `text`, richer value: the host writes both flavours in one clipboard
    // update and relays the fragment to the other viewers.
    if (html !== '') message.html = html
    this.sendJson(message)
  }

  private handleText(text: string): void {
    this.noteInbound()
    let message: ControlMessage
    try {
      message = JSON.parse(text) as ControlMessage
    } catch {
      this.handlers.onError?.('control message was not valid JSON')
      return
    }

    // Terminal control rides the session connection with the same shapes as
    // `/ws/terminal`. Take it before the session switch: a `term-*` type would
    // otherwise fall through to `default`, and a terminal `error` would be
    // reported as a session failure.
    if (this.routeTerminalMessage(text, message)) return

    switch (message.type) {
      case 'welcome': {
        const welcome = message as unknown as Welcome
        if (typeof welcome.session_token === 'string' &&
            welcome.session_token !== '') {
          this.resumeToken = welcome.session_token
          if (this.resumePort > 0) {
            rememberSession(this.resumeHost, this.resumePort, this.resumeToken)
          }
        }
        this.stopHelloRetry()
        // A welcome on a new socket, or the first welcome over the WebTransport
        // transport that replaces it, opens a fresh host session with its own
        // upload ids. Duplicate welcomes on the same socket do not bump it.
        const switchedTransport = this.wtPending && this.wt !== null
        if (!this.welcomed || switchedTransport) this.sessionEpoch_ += 1
        this.welcomed = true
        this.retryingAfterDrop = false
        this.armFirstFrameWatchdog()
        if (typeof welcome.transport_path === 'string' && this.transportPath === '') {
          this.transportPath = welcome.transport_path
        }
        // A host that answered `video_push` sends frames on its own clock
        // while this page is the one being looked at; the pull loop stays
        // quiet meanwhile so frames are not sent twice.
        this.pushSupported = welcome.video_push === true
        // An older core answers `viewer-frames` with `unknown_type`, and one
        // error per painted frame would flood the session. Only acknowledge
        // when the host said it understands the message.
        this.frameAckSupported = welcome.frame_ack === true
        this.iceServers = welcome.ice_servers ?? []
        if (this.wtPending && this.wt !== null) {
          // This welcome came over the WebTransport session: it is up, and the
          // socket has done its job (signaling and the certificate hash).
          this.wtPending = false
          this.retireSocket()
        } else if (this.lastConnect !== null) {
          void this.startWebTransport(
            welcome,
            this.lastConnect.host,
            this.lastConnect.token,
          )
        }
        this.watchVisibility()
        this.hostStreamCodecs = Array.isArray(welcome.stream_codecs)
          ? welcome.stream_codecs
          : []
        this.emitCodecOptions()
        this.handlers.onCodecRefusals?.(
          Array.isArray(welcome.codecs_refused) ? welcome.codecs_refused : [],
        )
        if (typeof welcome.codec_preference === 'string') {
          this.preferredCodec = welcome.codec_preference
          this.handlers.onCodecPreference?.(welcome.codec_preference)
        }
        if (typeof welcome.codec_available === 'boolean') {
          this.handlers.onCodecStatus?.(
            welcome.codec_available,
            welcome.codec_preference ?? 'auto',
          )
        }
        this.handlers.onWelcome?.(welcome)
        this.retryAttempts = 0
        this.stopRetryTimers()
        const now = performance.now()
        this.viewer.noteInbound(now)
        this.viewer.connected(now)
        this.scheduleWatermarkDeadline(now)
        this.startHeartbeatWatchdog()
        this.handlers.onPhase?.('live')
        this.startPing()
        // Ask for the first picture immediately. WebKitGTK reports the page
        // as hidden while its window is unfocused, so waiting for the visible
        // pull loop would leave a freshly opened session on "waiting for the
        // first frame" until the user clicks the window. A pushed session
        // gets its first picture from the host's clock instead.
        this.requestKeyframe()
        this.requestFrame()
        break
      }
      case 'rtc-offer':
        void this.acceptRtcOffer((message as unknown as { sdp?: string }).sdp ?? '')
        break
      case 'rtc-ice': {
        const ice = message as unknown as { candidate?: string; mid?: string }
        if (this.rtc && typeof ice.candidate === 'string' &&
            ice.candidate !== '') {
          void this.rtc
            .addIceCandidate({ candidate: ice.candidate, sdpMid: ice.mid ?? '' })
            .catch(() => undefined)
        }
        break
      }
      case 'hello_required': {
        // The host states its protocol window before asking for credentials.
        // A page that cannot be served stops here instead of making the user
        // spend a code on a hello the host would refuse anyway.
        const window = readProtocolWindow(message, PROTOCOL_VERSION)
        if (!window.compatible) {
          this.lastErrorCode = 'protocol_unsupported'
          this.lastErrorMessage = 'protocol_unsupported'
          this.stopHelloRetry()
          // The handshake deadline must not fire later and replace the reason
          // with "host did not respond".
          this.clearConnectWatchdogs()
          // Close before reporting: the UI reacts to the banner by tearing the
          // session down. 1000 is deliberate; the browser API rejects 1008
          // (policy violation) on `WebSocket.close`, so the reason carries the
          // code instead.
          this.ws?.close(1000, 'protocol_unsupported')
          logDiag('error', 'session.rejected', 'protocol_unsupported', {
            target: this.lastConnect
              ? `${this.lastConnect.host}:${this.lastConnect.port}`
              : undefined,
            host_min: Number.isFinite(window.min) ? window.min : undefined,
            host_max: Number.isFinite(window.max) ? window.max : undefined,
            viewer: PROTOCOL_VERSION,
          })
          this.handlers.onError?.('protocol_unsupported', 'protocol_unsupported')
          this.handlers.onPhase?.('error', 'protocol_unsupported')
          shellSession.notifyEnded('unauthorized')
          break
        }
        // The host asks for authentication; resend in case the first hello
        // was lost on the UDP path (a duplicate hello is harmless).
        this.sendHello()
        break
      }
      case 'access-requested':
        this.handlers.onAccessRequested?.(message.id ?? 0)
        break
      case 'display':
        if (typeof message.index === 'number') {
          this.handlers.onDisplay?.(
            message.index,
            Array.isArray(message.displays) ? message.displays : undefined,
          )
        }
        break
      case 'pong': {
        const sent = (message as { t?: number }).t
        if (typeof sent === 'number') {
          this.lastRttMs = Math.max(0, performance.now() - sent)
          this.handlers.onLatency?.(this.lastRttMs)
        }
        break
      }
      case 'ping':
        this.sendJson({ type: 'pong', t: (message as { t?: number }).t })
        break
      case 'cursor': {
        const w = message.w ?? 0
        const h = message.h ?? 0
        const rgba = message.rgba ? decodeBase64(message.rgba) : null
        if (
          rgba &&
          w > 0 &&
          h > 0 &&
          rgba.byteLength === w * h * 4 &&
          typeof message.serial === 'number'
        ) {
          this.handlers.onCursor?.({
            serial: message.serial,
            w,
            h,
            hotspotX: message.hotspotX ?? 0,
            hotspotY: message.hotspotY ?? 0,
            rgba,
          })
        }
        break
      }
      case 'cursor-position':
        noteCursorPosition({
          x: message.x ?? 0,
          y: message.y ?? 0,
          visible: message.visible !== false,
        })
        this.handlers.onCursorPosition?.({
          x: message.x ?? 0,
          y: message.y ?? 0,
          visible: message.visible !== false,
        })
        break
      case 'clipboard':
        if (message.action === 'applied') {
          // A per-copy receipt, not the remote value: it must never reach
          // `onClipboard`, which would write an empty string over the local
          // clipboard.
          this.handlers.onSessionEvent?.({
            kind: 'clipboard-applied',
            ...clipboardReceiptOf(message),
          })
          break
        }
        if (message.action === 'files') {
          this.handlers.onSessionEvent?.({
            kind: 'clipboard-files',
            // The legacy `clipboard/files` message always carries paths; the
            // union only exists because `clipboard-sync` reuses the field.
            files: (message.files ?? []) as ClipboardFileEntry[],
          })
        } else {
          this.handlers.onClipboard?.(
            message.text ?? '',
            clipboardHtmlField(message),
          )
        }
        break
      case 'clipboard-sync': {
        // Files and text share the message. An empty text must not clear the
        // local clipboard (files-only announcements used to do exactly that).
        const text = message.text ?? ''
        if (text !== '') {
          this.handlers.onClipboard?.(text, clipboardHtmlField(message))
        }
        const files = Array.isArray(message.files)
          ? (message.files as ClipboardPullFile[]).filter(
              (file) =>
                typeof file?.id === 'number' && file.id > 0 &&
                typeof file.name === 'string' && file.name !== '' &&
                typeof file.size === 'number',
            )
          : []
        // `image` names one of the files as a PNG painting. An older client
        // ignores the field and handles the list as ordinary files.
        let image: ClipboardSyncImage | undefined
        const rawImage = (message as { image?: unknown }).image
        if (
          typeof rawImage === 'object' && rawImage !== null &&
          typeof (rawImage as { id?: unknown }).id === 'number' &&
          typeof (rawImage as { name?: unknown }).name === 'string' &&
          typeof (rawImage as { size?: unknown }).size === 'number'
        ) {
          const hint = rawImage as {
            id: number
            name: string
            size: number
            hash?: unknown
          }
          const entry = files.find(
            (file) =>
              file.id === hint.id && file.size === hint.size &&
              file.name === hint.name,
          )
          // Only a hint that names an announced file is usable: it is a
          // pointer into `files`, not an independent payload.
          if (entry) {
            image = {
              id: entry.id,
              name: entry.name,
              size: entry.size,
              hash: typeof hint.hash === 'string' ? hint.hash : undefined,
              text: text !== '' ? text : undefined,
            }
          }
        }
        if (files.length > 0 || (message.omitted ?? 0) > 0) {
          this.handlers.onSessionEvent?.({
            kind: 'clipboard-pull-files',
            files,
            omitted:
              typeof message.omitted === 'number' && message.omitted > 0
                ? message.omitted
                : undefined,
            batch:
              typeof message.batch === 'string' && message.batch !== ''
                ? message.batch
                : undefined,
            batchIndex:
              typeof message.batch_index === 'number' &&
              Number.isSafeInteger(message.batch_index) &&
              message.batch_index >= 0
                ? message.batch_index
                : undefined,
            batchCount:
              typeof message.batch_count === 'number' &&
              Number.isSafeInteger(message.batch_count) &&
              message.batch_count > 1
                ? message.batch_count
                : undefined,
            image,
          })
        }
        break
      }
      case 'chat':
        if (message.action === 'history') {
          this.handlers.onSessionEvent?.({
            kind: 'chat-history',
            messages: (message.messages ?? []).map((item) =>
              toChatMessage(item as RawChatMessage),
            ),
          })
        } else if (message.action === 'message' && message.text) {
          this.handlers.onSessionEvent?.({
            kind: 'chat',
            message: toChatMessage({
              id: message.id ?? 0,
              from: message.from ?? 'remote',
              sender_name: message.sender_name,
              sender_id: message.sender_id,
              sender_session: message.sender_session,
              text: message.text,
              ts: message.ts ?? Date.now(),
            } as RawChatMessage),
          })
        }
        break
      case 'file':
        this.handlers.onSessionEvent?.({
          kind: 'file',
          message: message as unknown as FileMessage,
        })
        break
      case 'call':
        this.handlers.onSessionEvent?.({
          kind: 'call',
          action: message.action ?? '',
          hostMicrophone: message.host_microphone,
          startedMs: message.started_ms,
          message: message.message,
        })
        break
      case 'audio':
        // The marker precedes the resumed packet on the control channel; the
        // packet flag is the same signal when they travel apart (WebRTC).
        if (message.action === 'resume') {
          this.handlers.onSessionEvent?.({
            kind: 'audio-resume',
            rate:
              typeof message.rate === 'number' && message.rate > 0
                ? message.rate
                : undefined,
            channels:
              typeof message.channels === 'number' && message.channels > 0
                ? message.channels
                : undefined,
            // The host names the codec of this stretch. Absent on hosts that
            // predate Opus, so the page keeps whatever the welcome said.
            codec:
              typeof message.codec === 'string' && message.codec.length > 0
                ? message.codec
                : undefined,
            // The profile the host is encoding at, so a toolbar that names
            // it follows a live change without waiting for a reconnect.
            quality:
              typeof message.quality === 'string' && message.quality.length > 0
                ? message.quality
                : undefined,
          })
        }
        break
      case 'capture-stats':
        this.handlers.onCaptureStats?.({
          fps: typeof message.fps === 'number' ? message.fps : 0,
          buildMs: typeof message.build_ms === 'number' ? message.build_ms : 0,
          state:
            typeof message.state === 'string' && message.state.length > 0
              ? message.state
              : undefined,
          active:
            typeof message.active === 'boolean' ? message.active : undefined,
        })
        break
      case 'quality':
        // Retired host-global broadcast. Preset changes are now viewer-owned
        // (`session-preset`) and a host echo must never move the selector, so
        // there is deliberately nothing to apply here.
        break
      case 'session-preset':
        if (message.applied === true) {
          this.handlers.onSessionPresetApplied?.({
            applied: true,
            preset: typeof message.preset === 'string'
              ? message.preset
              : undefined,
            actual:
              message.actual !== null && typeof message.actual === 'object'
                ? message.actual
                : { fps: 0 },
          })
        }
        break
      case 'codec':
        if (message.av1 === true) {
          this.handlers.onCodec?.({
            wireBytes: typeof message.wire === 'number' ? message.wire : 0,
            decodedBytes:
              typeof message.decoded === 'number' ? message.decoded : 0,
            fullFrame: message.full === true,
            wireRate:
              typeof message.wire_rate === 'number' ? message.wire_rate : 0,
          })
        }
        break
      case 'stream-codec':
        if (typeof message.value === 'string') {
          this.handlers.onCodecPreference?.(message.value)
        }
        break
      case 'codec-status':
        if (typeof message.available === 'boolean') {
          this.handlers.onCodecStatus?.(
            message.available,
            typeof message.codec === 'string' ? message.codec : 'auto',
          )
        }
        break
      case 'stream-gap':
        if (message.reason === 'backpressure') {
          // The host dropped a frame from its own send queue. This is a local
          // backlog, not a broken path: remember it so a missing reference
          // cannot arm the relay fallback, and clear any wait armed before the
          // notice arrived. The viewer keeps its last picture and waits.
          this.lastBackpressureGapAt = performance.now()
          this.streamKeyframeWaitStarted = 0
          this.viewer.noteWaiting(performance.now(), 'stream-gap')
        }
        break
      case 'stream-epoch': {
        // A tile <-> video switch. The previous mode's references are dropped
        // here: no tile image or delta chain from the old epoch may be mixed
        // into the new one.
        const epoch =
          typeof message.epoch === 'number' ? message.epoch : 0
        const mode: 'tiles' | 'video' =
          message.mode === 'video' ? 'video' : 'tiles'
        this.lastStreamCodecKey = ''
        this.streamCodecNotified = false
        this.viewer.noteWaiting(performance.now(), 'epoch')
        // Bump the stream chain through the official reset: a decode callback
        // queued under the old epoch must not paint into this one, and pending
        // reorder frames / gap timers have to be dropped with it.
        this.resetStreamSequence()
        this.h264.close()
        for (const decoder of Object.values(this.vpxDecoders)) decoder?.close()
        this.vpxDecoders = {}
        if (mode === 'tiles') {
          // The host forces a full tile keyframe when it hands the picture
          // back. Lifting the "ignore stray tiles while streaming" window is
          // mandatory here: otherwise every tile delta after the hand-over
          // was swallowed for 15 s (and a reordered epoch message could wipe
          // the already-painted keyframe), leaving a frozen picture while
          // input kept working. Keep the current image until that keyframe
          // replaces every tile, and ask for one as a belt-and-braces repair
          // if the reordered/lost hand-over frame never arrives.
          this.lastStreamPaintAt = kNeverPainted
          this.requestKeyframeThrottled()
        } else {
          // Video: nothing may paint before the epoch's keyframe, so drop the
          // old picture and wait for it. Remember the hand-over so a missing
          // reference during it is not blamed on the P2P path.
          this.hasImage = false
          this.epochKeyframePendingAt = performance.now()
          this.handlers.onStreamEpoch?.(epoch, mode)
        }
        break
      }
      case 'logs': {
        const reply = message as unknown as Record<string, unknown>
        if (reply.action === 'tail') {
          const pending = this.pendingLogTail
          this.pendingLogTail = null
          if (this.logTailTimer !== null) {
            this.timers.clearTimeout(this.logTailTimer)
            this.logTailTimer = null
          }
          pending?.({
            tail: typeof reply.tail === 'string' ? reply.tail : '',
            size: typeof reply.size === 'number' ? reply.size : 0,
            lines: typeof reply.lines === 'number' ? reply.lines : 0,
          })
        } else if (reply.action === 'info') {
          const pending = this.pendingLogInfo
          this.pendingLogInfo = null
          if (this.logInfoTimer !== null) {
            this.timers.clearTimeout(this.logInfoTimer)
            this.logInfoTimer = null
          }
          pending?.({
            enabled: reply.enabled === true,
            directory:
              typeof reply.directory === 'string' ? reply.directory : '',
            retentionDays:
              typeof reply.retention_days === 'number'
                ? reply.retention_days
                : 7,
            currentBytes:
              typeof reply.current_bytes === 'number'
                ? reply.current_bytes
                : 0,
            file: typeof reply.file === 'string' ? reply.file : '',
          })
        }
        break
      }
      case 'relay-progress':
      case 'relay-join':
      case 'relay-join-ack':
      case 'relay-joined': {
        const stage = typeof message.stage === 'string'
          ? message.stage
          : 'joining'
        this.connectWatchdog.noteRelayProgress()
        logDiag('info', 'session.relay', stage, {
          target: this.lastConnect
            ? `${this.lastConnect.host}:${this.lastConnect.port}`
            : undefined,
        })
        this.handlers.onRelayProgress?.(stage)
        break
      }
      case 'transport':
        if (typeof message.mode === 'string') {
          const path = typeof message.path === 'string' ? message.path : message.mode
          if (path !== this.transportPath) {
            const previousPath = this.transportPath
            this.transportPath = path
            this.lastFrameResponseAt = performance.now()
            this.videoProbeAt = 0
            this.streamKeyframeWaitStarted = 0
            if (previousPath === 'relay' && path === 'p2p' && this.pingTimer !== null) {
              // Keep the displayed picture until a fresh baseline arrives.
              // Work queued on the relay must not paint over that baseline.
              this.resetFrameQueue()
              this.resetStreamSequence()
              this.hasImage = false
              this.pendingFrame = false
              this.tileAppliedAt.clear()
              this.pendingTiles.clear()
              this.viewer.noteWaiting(performance.now(), 'gap')
              this.requestKeyframeThrottled()
              if (this.wantsVideoPush()) this.sendRelayText({ type: 'request-frame' })
            }
          }
          this.handlers.onTransport?.(
            message.mode,
            typeof message.path === 'string' ? message.path : undefined,
            typeof message.protocol === 'string' ? message.protocol : undefined,
          )
        }
        break
      case 'error': {
        const code = typeof message.code === 'string' ? message.code : ''
        const text =
            typeof message.message === 'string' ? message.message : ''
        // A host that predates folder uploads or a custom destination answers
        // an unknown file action with an error frame. It belongs to the file
        // panel, not the session banner, so forward it as a file event and
        // leave the connection healthy.
        if (code === 'bad_file_action' || code === 'bad_action' ||
            code === 'unknown_action' || /unknown file action/i.test(text)) {
          this.handlers.onSessionEvent?.({
            kind: 'file',
            message: { action: 'error', code, message: text },
          })
          break
        }
        // An input event the host refused (an unknown key code, a pointer
        // already released, SendInput unavailable) says nothing about the
        // session. Never turn it into a session error: that used to raise the
        // red banner with a Reconnect button while the link was healthy.
        if (isInputErrorCode(code) ||
            (code === 'not_implemented' && message.what === 'input')) {
          const sent = this.recentInputPayloads
          const keys: string[] = []
          for (const raw of sent) {
            try {
              const event = JSON.parse(raw) as { code?: unknown; k?: unknown }
              const key = typeof event.code === 'string'
                ? event.code
                : typeof event.k === 'string' ? event.k : ''
              if (key !== '' && !keys.includes(key)) keys.push(key)
            } catch {
              // A malformed record only weakens the hint, never the session.
            }
          }
          this.recentInputPayloads = []
          // New hosts name the exact key ("unknown key code: MetaLeft").
          // Older ones send an empty message, so fall back to the codes that
          // were just sent instead of showing a bare `bad_input`.
          const named = text !== '' && text !== code
            ? text
            : `${code || 'bad_input'}${keys.length > 0 ? ` (${keys.join(', ')})` : ''}`
          const detail = redactDiagnosticText(named)
          logDiag('warn', 'input.rejected', detail, {
            code: code || undefined,
            keys: keys.join(',') || undefined,
            sent: sent.join(' ') || undefined,
          })
          const now = Date.now()
          if (now - this.lastInputNoticeAt >= 5000) {
            this.lastInputNoticeAt = now
            this.handlers.onSessionEvent?.({
              kind: 'notice',
              message: detail,
            })
          }
          break
        }
        // The host rejected our credentials (wrong or exhausted code); a
        // fresh code will arrive from the UI, so drop the stale resume token.
        if (code === 'unauthorized' || code === 'invalid_token' ||
            code === 'ip_banned' || code === 'too_many_attempts') {
          this.forgetResumeToken()
        }
        this.lastErrorCode = code
        this.lastErrorMessage =
            typeof message.message === 'string' ? message.message : code
        if (/hello/i.test(this.lastErrorMessage)) {
          // A request outraced our hello (a UDP reordering/loss race): send
          // it again instead of failing the whole session.
          this.sendHello()
        } else {
          this.stopHelloRetry()
        }
        this.handlers.onError?.(
          this.lastErrorMessage || code || 'error', code || undefined)
        break
      }
      default:
        break
    }
  }

  /// Hand one control message to the terminal channel when it belongs there.
  /// Returns true when the message was consumed.
  ///
  /// A `term-*` type this version does not know is consumed too: the session
  /// switch must not see a newer host's terminal message as session traffic.
  /// Terminal errors name their tab (`id`); session-level errors never do, so
  /// the id is what tells the two apart.
  private routeTerminalMessage(text: string, message: ControlMessage): boolean {
    const fields = message as unknown as Record<string, unknown>
    const isTerminal =
      isTerminalMessageType(fields.type) ||
      (fields.type === 'error' && Number.isInteger(fields.id))
    if (!isTerminal) return false
    const control = decodeControl(text)
    if (control !== null) {
      this.handlers.onSessionEvent?.({
        kind: 'terminal-control',
        message: control,
      })
    }
    return true
  }

  private frameQueueGeneration = 0

  private resetFrameQueue(): void {
    this.frameQueueGeneration += 1
    this.tileEpoch += 1
    this.frameQueue = Promise.resolve()
    this.frameQueueDepth = 0
  }

  /// Chains asynchronous frame work with a hard depth bound. Returns false
  /// when the frame was dropped; `onOverflow` lets the caller ask for a repair
  /// or a keyframe instead of letting latency accumulate.
  private queueFrameWork(
    work: () => Promise<void>,
    onOverflow?: () => void,
  ): boolean {
    if (this.frameQueueDepth >= kMaxQueuedDecodes) {
      onOverflow?.()
      return false
    }
    const generation = this.frameQueueGeneration
    this.frameQueueDepth += 1
    this.frameQueue = this.frameQueue
      .then(() => {
        if (generation === this.frameQueueGeneration) return work()
      })
      .catch((error: unknown) => {
        if (generation !== this.frameQueueGeneration) return
        const message =
          error instanceof Error ? error.message : 'frame decode failed'
        logDiag('error', 'frame.decode', message)
        this.handlers.onError?.(message)
      })
      .finally(() => {
        if (generation === this.frameQueueGeneration) this.frameQueueDepth -= 1
      })
    return true
  }

  private handleBinary(buffer: ArrayBuffer): void {
    this.noteInbound()
    try {
      const packet = decodePacket(buffer)
      if (packet.type === PacketType.audio) {
        if ((packet.flags & PacketFlag.audioResume) !== 0) {
          this.handlers.onSessionEvent?.({ kind: 'audio-resume' })
        }
        this.handlers.onSessionEvent?.({
          kind: 'audio',
          data: packet.payload,
        })
        return
      }
      if (packet.type === PacketType.voice) {
        this.handlers.onSessionEvent?.({
          kind: 'voice',
          data: packet.payload,
        })
        return
      }
      if (packet.type === PacketType.terminalData) {
        const body = decodeTerminalBody(packet.payload)
        // Only output is host -> viewer. An input body arriving back is a peer
        // framing bug, not something to type into the terminal.
        if (body === null || body.kind !== TERM_FRAME_OUTPUT) return
        this.handlers.onSessionEvent?.({
          kind: 'terminal-data',
          id: body.id,
          seq: body.seq,
          data: body.data,
        })
        return
      }
      if (packet.type === PacketType.fileData) {
        const payload = packet.payload
        if (payload.byteLength >= 16) {
          const view = new DataView(
            payload.buffer,
            payload.byteOffset,
            payload.byteLength,
          )
          this.handlers.onSessionEvent?.({
            kind: 'file-chunk',
            id: view.getUint32(0, true),
            offset: Number(view.getBigUint64(8, true)),
            data: payload.subarray(16),
          })
        }
        return
      }
      if (packet.type === PacketType.clipboardFile) {
        const payload = packet.payload
        if (payload.byteLength >= 16) {
          const view = new DataView(
            payload.buffer,
            payload.byteOffset,
            payload.byteLength,
          )
          this.handlers.onSessionEvent?.({
            kind: 'clipboard-pull-chunk',
            id: view.getUint32(0, true),
            status: view.getUint32(4, true),
            offset: Number(view.getBigUint64(8, true)),
            data: payload.subarray(16),
          })
        }
        return
      }
      if (packet.type === PacketType.tileClock) {
        this.handleTileClock(packet.payload)
        return
      }
      if (packet.type === PacketType.tileSeq) {
        // The whole block map arrives as one packet, usually deflated. Handle
        // it on the frame queue so it is compared after the frames it
        // describes have been received.
        if ((packet.flags & PacketFlag.compressed) !== 0) {
          const payload = packet.payload
          const epoch = this.tileEpoch
          // Clock maps are advisory: under backlog, skip one (the next arrives
          // in about 100 ms) rather than queueing behind a busy decoder.
          this.queueFrameWork(async () => {
            let inflated: Uint8Array
            try {
              inflated = await inflateTile(payload)
            } catch (error) {
              if (epoch !== this.tileEpoch) return
              // A truncated or badly wrapped clock map used to reject on the
              // frame queue, which raised the whole session into the fatal
              // error banner with the browser's raw
              // "TypeError: Failed to Decode Data." text. The next map arrives
              // shortly; record it and carry on.
              const now = performance.now()
              if (now - this.lastClockInflateLog >= 1000) {
                this.lastClockInflateLog = now
                const message =
                  error instanceof Error ? error.message : String(error)
                logDiag('warn', 'clock.inflate', message, {
                  bytes: payload.byteLength,
                })
                this.sendJson({
                  type: 'client-log',
                  text:
                    `clock inflate failed bytes=${payload.byteLength}: ` +
                    message,
                })
              }
              return
            }
            if (epoch !== this.tileEpoch) return
            this.handleTileSeq(inflated)
          })
        } else {
          this.handleTileSeq(packet.payload)
        }
        return
      }
      if (packet.type !== PacketType.frame) return
      this.pendingFrame = false
      const frame = parseFramePayload(packet.payload)
      const now = performance.now()
      this.lastFrameResponseAt = now
      this.videoProbeAt = 0
      this.noteFrameClock(packet.tsUs)
      const streamCodec =
        frame.codec === Codec.h264Stream ||
        frame.codec === Codec.vp8Stream ||
        frame.codec === Codec.vp9Stream ||
        frame.codec === Codec.av1Stream
      // A frame with no tiles is the host's "nothing changed, wait" heartbeat.
      // It proves the link is alive, but paints nothing: keep the last picture
      // (and the stream reference chain) untouched, and do not reject it,
      // count it as a gap/drop, or ask for a keyframe. A real frame arriving
      // later resumes normally.
      if (isWireFrameHeartbeat(frame, FrameFlag.keyframe, streamCodec)) {
        const beat = noteEmptyWireFrame(now, this.emptyFrameCount)
        this.lastFrameResponseAt = beat.lastFrameResponseAt
        this.videoProbeAt = beat.videoProbeAt
        this.emptyFrameCount = beat.emptyFrameCount
        this.viewer.noteWaiting(now, 'empty')
        this.handlers.onWireFrame?.()
        return
      }
      this.noteReceived(frame, (packet.flags & PacketFlag.tileRefresh) !== 0)

      if (streamCodec) {
        const streamCodecKey =
          frame.codec === Codec.av1Stream
            ? 'av1'
            : frame.codec === Codec.vp9Stream
              ? 'vp9'
              : frame.codec === Codec.vp8Stream
                ? 'vp8'
                : 'h264'
        // A different stream codec starts from zero: its first picture must
        // be a keyframe, or the deltas decode onto the previous codec's chain.
        if (streamCodecKey !== this.lastStreamCodecKey) {
          this.lastStreamCodecKey = streamCodecKey
          this.resetStreamSequence()
        }
        // A codec this WebView already proved it cannot decode: ignore its
        // frames until the host switches (it will, on the next hello).
        if (this.disabledStreamCodecs.has(streamCodecKey)) {
          this.viewer.noteWaiting(performance.now(), 'dropped')
          return
        }
        // Low-delay stream: one whole screen per packet, decoded by WebCodecs
        // (H.264 as Annex-B, VP8/VP9 as raw codec frames). Like the AV1 stream
        // it only decodes on top of the previous picture, so nothing is
        // painted until a keyframe arrived.
        if ((frame.flags & FrameFlag.keyframe) !== 0) this.hasImage = true
        if (!this.hasImage) {
          this.rejectStream('no-image', frame, packet.tsUs)
          this.requestKeyframeForMissingStream()
          this.noteMissingStreamKeyframe()
          return
        }
        const keyframe = (frame.flags & FrameFlag.keyframe) !== 0
        if (this.frameAgeMs(packet.tsUs) > 1000) {
          // An old delta is useless, but an old *keyframe* is still the only
          // frame that can bootstrap a chain. Dropping it for age (it rides
          // the slower reliable relay) left a fresh viewer with nothing to
          // decode, and the replacement keyframe met the same fate.
          if (!keyframe || this.streamHasImage) {
            this.rejectStream('stale', frame, packet.tsUs)
            this.handlers.onFrameDropped?.()
            return
          }
        }
        this.handlers.onWireFrame?.()
        if (!this.streamCodecNotified) {
          this.streamCodecNotified = true
          this.handlers.onStreamVideo?.(
            frame.codec === Codec.h264Stream
              ? 'h264'
              : frame.codec === Codec.vp9Stream
                ? 'vp9'
                : frame.codec === Codec.av1Stream
                  ? 'av1'
                  : 'vp8',
          )
        }
        // A copy: WebCodecs keeps the buffer until the chunk is consumed, and
        // the packet's view belongs to the caller.
        const accessUnit = new Uint8Array(frame.tiles[0]!.data)
        const item: PendingStreamFrame = {
          frame,
          bytes: buffer.byteLength,
          tsUs: packet.tsUs,
          keyframe,
          accessUnit,
          streamCodecKey,
        }

        if (keyframe) {
          // Keyframes ride the reliable relay, deltas the low-latency P2P
          // path. The keyframe can therefore arrive after deltas that already
          // advanced the picture: it is stale then and must not rewind the
          // sequence, or every later delta looks like a gap.
          if (
            this.streamHasImage &&
            this.lastStreamSeq >= 0 &&
            frame.frameSeq < this.lastStreamSeq &&
            packet.tsUs <= this.lastStreamTsUs
          ) {
            this.rejectStream('late-keyframe', frame, packet.tsUs)
            return
          }
          this.streamChain += 1
          this.clearStreamGapWait()
          this.streamPending = []
          // Rebuild the decoder from this keyframe: nothing from the old
          // reference chain may survive into the new one.
          this.streamDecoderFor(frame).close()
          this.streamHasImage = true
          this.lastStreamSeq = frame.frameSeq
          this.latestFrameSeq = frame.frameSeq
          this.streamKeyframeWaitStarted = 0
          this.epochKeyframePendingAt = 0
          this.submitStreamFrame(item)
          return
        }

        if (!this.streamHasImage || this.lastStreamSeq < 0) {
          // Nothing painted for this codec yet: a delta has no reference it
          // can use. Wait for the keyframe the switch starts with.
          this.rejectStream('no-keyframe', frame, packet.tsUs)
          this.requestKeyframeForMissingStream()
          this.noteMissingStreamKeyframe()
          return
        }
        if (frame.frameSeq <= this.lastStreamSeq) {
          // Late or duplicated: its picture is older than what is already on
          // screen. Dropping it without touching the decoder is what keeps
          // UDP reordering from forcing a keyframe every other frame.
          this.rejectStream('late', frame, packet.tsUs)
          return
        }
        if (frame.frameSeq === this.lastStreamSeq + 1) {
          this.lastStreamSeq = frame.frameSeq
          if (frame.frameSeq > this.latestFrameSeq) {
            this.latestFrameSeq = frame.frameSeq
          }
          this.submitStreamFrame(item)
          this.drainStreamPending()
          return
        }
        // A hole: hold this frame briefly so the missing predecessor can
        // arrive (UDP reordering, or a keyframe still on the relay path).
        this.bufferStreamFrame(item)
        return
      }
      if ((packet.flags & PacketFlag.tileRefresh) !== 0) {
        // A tile refresh carries exact pixels, so it can establish the first
        // picture: the AV1 stream sends everything as a refresh, and without
        // this the page would refuse every frame of a fresh stream and stay
        // frozen while asking for a keyframe that also arrives as a refresh.
        // While a stream was just on screen, a partial refresh is the host
        // filling in for a gap; painting it turned a seamless stream into a
        // tile flash. A *keyframe* refresh is different: it is the host's
        // deliberate hand-over back to tiles (it forces a full frame when it
        // leaves the stream), and ignoring it kept the page frozen for up to
        // fifteen seconds after the stream settled.
        const refreshKeyframe = (frame.flags & FrameFlag.keyframe) !== 0
        if (tilesHoldStream(this.preferredCodec, refreshKeyframe,
                            this.lastStreamPaintAt, performance.now())) {
          return
        }
        if (refreshKeyframe) this.lastStreamPaintAt = kNeverPainted
        this.forgetStreamPicture()
        if ((frame.flags & FrameFlag.keyframe) !== 0) this.hasImage = true
        if (!this.hasImage) {
          this.viewer.noteWaiting(performance.now(), 'keyframe')
          this.requestKeyframeThrottled()
          return
        }
        if (isDeflatedCodec(frame.codec)) {
          // Repairs ride the same chain; under backlog the next tile clock
          // re-asks for these cells, so skipping one is harmless.
          this.queueFrameWork(
            () =>
              this.deliverCompressed(frame, buffer.byteLength, packet.tsUs,
                                     true),
            () => {
              this.handlers.onFrameDropped?.()
              this.queueTileRefresh(frame, packet.tsUs)
            },
          )
        } else {
          this.deliver(frame, buffer.byteLength, packet.tsUs, true)
        }
        return
      }
      // A capture-source swap (lock screen, UAC, or coming back from it)
      // restarts the host's encoder, and it streams tiles until the new
      // encoder is ready. Painting them made the picture flash to tiles and
      // stutter for several seconds; keep the last stream picture instead and
      // let the stream resume, unless the viewer actually asked for tiles.
      // A tile keyframe is exempt: the host forces one when it deliberately
      // hands the picture back to tiles, and dropping it froze the picture
      // until the suppression window expired.
      const tileKeyframe = (frame.flags & FrameFlag.keyframe) !== 0
      if (tilesHoldStream(this.preferredCodec, tileKeyframe,
                          this.lastStreamPaintAt, performance.now())) {
        return
      }
      // Any picture that is not a stream frame resets the stream chain: the
      // next stream frame must be a keyframe, even when it is the same codec
      // as the one used before the tiles. Without this the page decoded the
      // first deltas on the old reference chain and smeared the picture until
      // a keyframe happened to arrive.
      if (tileKeyframe) this.lastStreamPaintAt = kNeverPainted
      this.forgetStreamPicture()
      const keyframe = (frame.flags & FrameFlag.keyframe) !== 0
      // A frame that spent more than a second in flight is worse than a
      // skipped one: showing it late causes visible lag. Drop it and ask for
      // a fresh keyframe instead. Keyframes are exempt: a large first
      // keyframe can take seconds over a slow or lossy link, and dropping it
      // would leave the session with no picture at all.
      if (!keyframe && this.frameAgeMs(packet.tsUs) > 1000) {
        this.handlers.onFrameDropped?.()
        this.queueTileRefresh(frame, packet.tsUs)
        return
      }
      if (frame.frameSeq > this.latestFrameSeq) {
        this.latestFrameSeq = frame.frameSeq
      } else if (!keyframe) {
        // A newer frame is already queued; this delta would apply on the
        // wrong base image.
        this.handlers.onFrameDropped?.()
        this.queueTileRefresh(frame, packet.tsUs)
        return
      }
      // Count pulls that completed, even when the screen did not change. The
      // auto quality controller uses this as a congestion signal.
      this.handlers.onWireFrame?.()

      if (isDeflatedCodec(frame.codec)) {
        const epoch = this.tileEpoch
        this.queueFrameWork(
          async () => {
            if (epoch !== this.tileEpoch) return
            await this.deliverCompressed(
              frame,
              buffer.byteLength,
              packet.tsUs,
            )
          },
          () => {
            this.handlers.onFrameDropped?.()
            this.queueTileRefresh(frame, packet.tsUs)
          },
        )
        return
      }

      this.deliver(frame, buffer.byteLength, packet.tsUs)
    } catch (error) {
      this.pendingFrame = false
      const message =
        error instanceof ProtocolError ? error.message : 'could not decode frame'
      logDiag(
        'error',
        'frame.packet',
        error instanceof Error ? error.message : message,
      )
      this.handlers.onError?.(message)
    }
  }

  private async deliverCompressed(
    frame: Frame,
    byteLength: number,
    tsUs: number,
    refresh = false,
  ): Promise<void> {
    if (!refresh && (frame.flags & FrameFlag.keyframe) === 0) {
      if (frame.frameSeq < this.latestFrameSeq ||
          this.frameAgeMs(tsUs) > 1000) {
        this.handlers.onFrameDropped?.()
        this.queueTileRefresh(frame, tsUs)
        return
      }
    }
    const bytesPerPixel = codecBytesPerPixel(frame.codec)
    if (bytesPerPixel === 0) throw new Error('unsupported deflate codec')
    const epoch = this.tileEpoch
    let tiles: Frame['tiles']
    try {
      tiles = await Promise.all(
        frame.tiles.map(async (tile) => {
          const data = await inflateTile(tile.data)
          if (data.byteLength !== tile.w * tile.h * bytesPerPixel) {
            throw new Error('tile size mismatch after decompression')
          }
          return { ...tile, data }
        }),
      )
    } catch (error) {
      if (epoch !== this.tileEpoch) return
      // A lost/truncated tile is a transport problem, not a fatal session
      // error. The old path threw this into the UI as
      // "TypeError: Failed to Decode Data." even though the next keyframe or
      // tile-clock repair would have recovered the picture. Drop the frame,
      // ask the host for a fresh keyframe, and keep the last picture.
      this.handlers.onFrameDropped?.()
      this.requestKeyframeThrottled()
      const now = performance.now()
      if (now - this.lastTileInflateLog >= 1000) {
        this.lastTileInflateLog = now
        const message =
          error instanceof Error ? error.message : String(error)
        const bytes = frame.tiles.reduce(
          (total, tile) => total + tile.data.byteLength,
          0,
        )
        logDiag('warn', 'frame.inflate', message, {
          codec: frame.codec,
          tiles: frame.tiles.length,
          seq: frame.frameSeq,
          bytes,
        })
        this.sendJson({
          type: 'client-log',
          text:
            `tile inflate failed codec=${frame.codec} ` +
            `tiles=${frame.tiles.length} seq=${frame.frameSeq}: ` +
            message,
        })
      }
      return
    }
    if (epoch !== this.tileEpoch) return
    this.deliver({ ...frame, tiles }, byteLength, tsUs, refresh)
  }

  private deliver(frame: Frame, byteLength: number, tsUs: number,
                  refresh = false): void {
    if (!refresh) {
      if ((frame.flags & FrameFlag.keyframe) !== 0) {
        this.hasImage = true
        if (frame.tiles.length !== 0) this.streamKeyframeWaitStarted = 0
      } else if (!this.hasImage) {
        // A delta cannot be drawn over an image that does not exist yet. The
        // server requests a keyframe on our behalf; the next frames will carry
        // it. If that keyframe was lost on the UDP path, ask again, but leave
        // it time to arrive instead of piling up more encodes.
        const now = performance.now()
        if (now - this.lastKeyframeRecovery >= kKeyframeRecoveryMs) {
          this.lastKeyframeRecovery = now
          this.requestKeyframe()
        }
        return
      }
    }
    // A keyframe with no tiles would mean an empty screen; nothing to draw.
    if (frame.tiles.length === 0) return

    // A repair (tile refresh) snapshots the host's current pixels. A delta
    // that was already in flight when the repair was produced has an older
    // capture timestamp, and painting it would put the stale pixels back.
    // Skip any tile whose cells already hold newer pixels; the tile clock
    // repairs the skipped cells if they are genuinely behind.
    let tiles = frame.tiles
    if (!refresh) {
      tiles = frame.tiles.filter((tile) =>
        !this.tileCellKeys(tile.x, tile.y, tile.w, tile.h).some(
          (key) => (this.tileAppliedAt.get(key) ?? 0) > tsUs,
        ),
      )
      if (tiles.length === 0) return
    }
    const painted = tiles === frame.tiles ? frame : { ...frame, tiles }

    this.noteApplied(painted, tsUs)
    this.noteFramePainted(painted.frameSeq)
    // The picture is ready: compare the host's capture stamp with this page's
    // clock so a report can say how old the frame already was.
    noteFrameAge(Date.now(), tsUs)
    this.handlers.onFrame?.(painted, byteLength)
  }

  /// The host's per-cell freshness map. Cells whose newest pixels are more
  /// than a second newer than what this client applied were missed on the
  /// wire; ask for them again. A lost tile refresh therefore repairs itself
  /// on the next clock instead of leaving a stale rectangle on screen.
  private handleTileClock(payload: Uint8Array): void {
    if (payload.byteLength < 8) return
    const view = new DataView(payload.buffer, payload.byteOffset,
                              payload.byteLength)
    const cols = view.getUint16(0, true)
    const rows = view.getUint16(2, true)
    const cell = view.getUint16(4, true)
    if (cols === 0 || rows === 0 || cell !== 128) return
    if (payload.byteLength < 8 + cols * rows * 8) return
    if (!this.hasImage) {
      this.requestKeyframeThrottled()
      return
    }
    const now = performance.now()
    if (now - this.lastClockRequest < 1000) return
    const tiles: Array<{ x: number; y: number; w: number; h: number }> = []
    for (let row = 0; row < rows; row += 1) {
      let runStart = -1
      for (let col = 0; col <= cols; col += 1) {
        let staleCell = false
        if (col < cols) {
          const hostTs = Number(
            view.getBigUint64(8 + (row * cols + col) * 8, true),
          )
          const applied = this.tileAppliedAt.get(`${col},${row}`) ?? 0
          staleCell = hostTs > applied + 1_000_000
        }
        if (staleCell && runStart < 0) runStart = col
        if (!staleCell && runStart >= 0) {
          tiles.push({
            x: runStart * cell,
            y: row * cell,
            w: (col - runStart) * cell,
            h: cell,
          })
          runStart = -1
        }
      }
    }
    if (tiles.length === 0) return
    this.lastClockRequest = now
    this.sendJson({ type: 'request-tiles', tiles: tiles.slice(0, 64) })
  }

  /// Names the cells this client missed: the host reports the capture
  /// sequence of every 128 px cell, and anything newer than what was received
  /// is asked for at once. Unlike the timestamp clock there is no one-second
  /// window, so a lost frame is repaired on the next frame response.
  private handleTileSeq(payload: Uint8Array): void {
    if (payload.byteLength < 8) return
    const view = new DataView(payload.buffer, payload.byteOffset,
                              payload.byteLength)
    const cols = view.getUint16(0, true)
    const rows = view.getUint16(2, true)
    const cell = view.getUint16(4, true)
    if (cols === 0 || rows === 0 || cell !== 128) return
    if (payload.byteLength < 8 + cols * rows * 4) return
    if (!this.hasImage) {
      this.requestKeyframeThrottled()
      return
    }
    const now = performance.now()
    if (now - this.lastSeqRequest < 100) return
    const tiles: Array<{ x: number; y: number; w: number; h: number }> = []
    for (let row = 0; row < rows; row += 1) {
      let runStart = -1
      for (let col = 0; col <= cols; col += 1) {
        let behind = false
        if (col < cols) {
          const hostSeq = view.getUint32(8 + (row * cols + col) * 4, true)
          const mine = this.cellReceivedSeq.get(`${col},${row}`)
          behind = mine === undefined ? hostSeq > 0 : hostSeq > mine
        }
        if (behind && runStart < 0) runStart = col
        if (!behind && runStart >= 0) {
          tiles.push({
            x: runStart * cell,
            y: row * cell,
            w: (col - runStart) * cell,
            h: cell,
          })
          runStart = -1
        }
      }
    }
    if (tiles.length === 0) return
    this.lastSeqRequest = now
    this.sendJson({ type: 'request-tiles', tiles: tiles.slice(0, 64) })
  }

  private tileCellKeys(x: number, y: number, w: number, h: number): string[] {
    const cell = 128
    const keys: string[] = []
    const firstX = Math.floor(x / cell)
    const firstY = Math.floor(y / cell)
    const lastX = Math.floor((x + Math.max(1, w) - 1) / cell)
    const lastY = Math.floor((y + Math.max(1, h) - 1) / cell)
    for (let cy = firstY; cy <= lastY; ++cy) {
      for (let cx = firstX; cx <= lastX; ++cx) {
        keys.push(`${cx},${cy}`)
      }
    }
    return keys
  }

  private noteApplied(frame: Frame, tsUs: number): void {
    for (const tile of frame.tiles) {
      for (const key of this.tileCellKeys(tile.x, tile.y, tile.w, tile.h)) {
        const previous = this.tileAppliedAt.get(key)
        if (previous === undefined || tsUs > previous) {
          this.tileAppliedAt.set(key, tsUs)
        }
      }
    }
  }

  /// Records the capture sequence each cell was delivered up to. A tile
  /// refresh snapshots the host's current pixels, so it counts as the newest
  /// frame the client has seen.
  private noteReceived(frame: Frame, refresh: boolean): void {
    const seq = refresh ? Math.max(0, this.latestFrameSeq) : frame.frameSeq
    for (const tile of frame.tiles) {
      for (const key of this.tileCellKeys(tile.x, tile.y, tile.w, tile.h)) {
        const previous = this.cellReceivedSeq.get(key)
        if (previous === undefined || seq > previous) {
          this.cellReceivedSeq.set(key, seq)
        }
      }
    }
  }

  /// Queue a tile-level refresh for a dropped frame. Cells already covered by
  /// a newer frame (greater capture timestamp) are skipped: the picture there
  /// is newer than the dropped packet.
  private queueTileRefresh(frame: Frame, tsUs: number): void {
    if (!this.hasImage) {
      this.requestKeyframeThrottled()
      return
    }
    for (const tile of frame.tiles) {
      const keys = this.tileCellKeys(tile.x, tile.y, tile.w, tile.h)
      const stale = keys.some((key) => {
        const applied = this.tileAppliedAt.get(key)
        return applied === undefined || applied < tsUs
      })
      if (!stale) continue
      const key = `${tile.x},${tile.y},${tile.w},${tile.h}`
      this.pendingTiles.set(key, {
        x: tile.x,
        y: tile.y,
        w: tile.w,
        h: tile.h,
        ts: tsUs,
      })
    }
    if (this.pendingTiles.size === 0 || this.refreshTimer !== null) return
    this.refreshTimer = this.timers.setTimeout(() => {
      this.refreshTimer = null
      if (!this.isLive() || this.pendingTiles.size === 0) return
      // Re-check right before sending: a newer frame may have covered these
      // tiles while the mark was queued (a laggy link can deliver the mark
      // after the replacement pixels).
      const tiles = Array.from(this.pendingTiles.values())
        .filter((tile) =>
          this.tileCellKeys(tile.x, tile.y, tile.w, tile.h).some((key) => {
            const applied = this.tileAppliedAt.get(key)
            return applied === undefined || applied < tile.ts
          }),
        )
        .slice(0, 64)
      this.pendingTiles.clear()
      if (tiles.length === 0) return
      this.sendJson({
        type: 'request-tiles',
        tiles: tiles.map(({ x, y, w, h }) => ({ x, y, w, h })),
      })
    }, 200)
  }

  /// Any message proves the link is alive. A pong can sit behind a large frame
  /// on the same TCP/QUIC stream, so the watchdog measures total silence
  /// rather than pong latency. Empty heartbeat frames also prove the link is
  /// alive: they never count as a picture and never cause a disconnect.
  private noteInbound(): void {
    this.viewer.noteInbound(performance.now())
  }

  private startPing(): void {
    this.stopPing()
    const ping = () => {
      if (!this.isLive()) return
      this.checkP2pVideo()
      this.sendJson({ type: 'ping', t: performance.now() })
    }
    ping()
    this.pingTimer = this.timers.setInterval(ping, kPingIntervalMs)
  }

  /// Coalesces keyframe requests while stale frames are being dropped.
  /// Picks the host-global stream codec; "auto" restores the hardware-first
  /// order. The host rejects a codec it cannot encode.
  setStreamCodec(value: string): void {
    if (!this.isLive()) return
    this.preferredCodec = value
    // Drop the frames already queued: a backlog of full-screen tiles kept the
    // decoder and the UI busy for seconds after the user asked for a
    // different codec, so the switch looked like it was ignored. Bumping the
    // epoch makes every queued entry a no-op.
    this.tileEpoch += 1
    this.pendingTiles.clear()
    this.pendingFrame = false
    this.sendJson({ type: 'stream-codec', value })
  }

  /// Records the probe result in the same format everywhere, including the
  /// reason a codec was rejected. The reason is capped at 80 characters so a
  /// long decoder stack does not fill the ring buffer.
  private logCodecProbeFailure(
    codec: StreamCodec,
    attempt: number,
    reason: string,
  ): void {
    logDiag('warn', 'video.codec', undefined, {
      result: 'unsupported',
      codec,
      attempt,
      reason: reason.length > 80 ? reason.slice(0, 80) : reason,
    })
  }

  private logCodecProbeOk(codec: StreamCodec): void {
    logDiag('info', 'video.codec', undefined, { result: 'ok', codec })
  }

  /// Sets one codec's capability flag and tells the host again when it
  /// changed. A hello may already have gone out without the flag (or with a
  /// stale one), so the host has to re-evaluate which stream codec every
  /// viewer can take.
  private setStreamCodecCapable(codec: StreamCodec, capable: boolean): void {
    if (codec === 'h264') {
      if (this.h264Capable === capable) return
      this.h264Capable = capable
    } else if (codec === 'vp8') {
      if (this.vp8Capable === capable) return
      this.vp8Capable = capable
    } else if (codec === 'vp9') {
      if (this.vp9Capable === capable) return
      this.vp9Capable = capable
    } else {
      if (this.av1NativeCapable === capable) return
      this.av1NativeCapable = capable
    }
    this.emitCodecOptions()
    if (this.isLive() && this.helloPayload !== null) this.sendHello(false)
  }

  /// Narrows the host's list to what this page can actually decode. AV1 is
  /// decoded by the page itself through WebCodecs, so it needs the real
  /// decode probe, not just the host's list.
  private emitCodecOptions(): void {
    const usable = this.hostStreamCodecs.filter((codec) => {
      // "tiles" is a host mode, not a decoder: it is always selectable.
      if (codec === 'tiles') return true
      if (codec === 'av1') return this.av1NativeCapable
      if (codec === 'h264') return this.h264Capable
      if (codec === 'vp9') return this.vp9Capable
      if (codec === 'vp8') return this.vp8Capable
      return false
    })
    this.handlers.onCodecOptions?.(usable)
  }

  private vpxDecoder(codec: VpxCodec): VpxStreamDecoder {
    let decoder = this.vpxDecoders[codec]
    if (decoder === undefined) {
      decoder = new VpxStreamDecoder(codec)
      // The WebView's console is not reachable; ride the control channel so
      // the local core can print why a stream decoder failed.
      decoder.onError = (message: string) => {
        const failures = (this.streamDecodeFailures.get(codec) ?? 0) + 1
        this.streamDecodeFailures.set(codec, failures)
        const now = performance.now()
        if (now - this.lastDecoderLog >= 1000) {
          this.lastDecoderLog = now
          logDiag('error', 'stream.decode', message, {
            codec,
            failures,
          })
          this.sendJson({ type: 'client-log', text: message })
        }
        // A codec that fails every keyframe cannot be streamed here: stop
        // claiming it, so the host's supervisor switches to one that works
        // instead of the picture staying frozen.
        if (failures >= 3) this.disableStreamCodec(codec)
      }
      this.vpxDecoders[codec] = decoder
    }
    return decoder
  }

  /// This WebView cannot decode `codec` (see probeStreamCodec): drop the
  /// claim, tell the host again, and stop the decoder from asking for
  /// keyframes that can never be shown. The codec is not written off for the
  /// session: a desktop switch (lock screen, UAC) hands the decoder a few
  /// frames it cannot use, so the probe runs again with the same retry budget
  /// as the initial one. Only a final failure keeps it off.
  private disableStreamCodec(codec: VpxCodec): void {
    if (this.disabledStreamCodecs.has(codec)) return
    this.disabledStreamCodecs.add(codec)
    logDiag('warn', 'stream.codec-disabled', undefined, {
      codec,
      failures: this.streamDecodeFailures.get(codec) ?? 0,
    })
    this.streamDecodeFailures.delete(codec)
    this.vpxDecoders[codec]?.close()
    this.setStreamCodecCapable(codec, false)
    // Wait one retry interval before the first re-probe: the desktop may
    // still be switching, and an immediate probe used to fail for that
    // reason alone.
    const timer = this.timers.setTimeout(() => {
      this.codecReprobeTimers.delete(timer)
      if (!this.disabledStreamCodecs.has(codec)) return
      void probeWithRetry(() => probeStreamCodec(codec), {
        onFailure: (attempt, reason) =>
          this.logCodecProbeFailure(codec, attempt, reason),
      }).then((run) => {
        if (!run.ok || !this.disabledStreamCodecs.has(codec)) return
        this.disabledStreamCodecs.delete(codec)
        this.streamDecodeFailures.delete(codec)
        this.logCodecProbeOk(codec)
        logDiag('info', 'stream.codec-enabled', 'probe passed again', { codec })
        this.setStreamCodecCapable(codec, true)
      })
    }, kCodecProbeRetryDelayMs)
    this.codecReprobeTimers.add(timer)
  }

  /// Diagnostic: a picture that suddenly turns (nearly) black. Reported once
  /// per occurrence so "the screen flashed black" can be traced to the decoded
  /// picture -- and therefore to the host or the decoder -- rather than to the
  /// canvas that shows it.
  private noteFrameLuma(
    picture: VideoFrame,
    codec: string,
    keyframe: boolean,
  ): void {
    try {
      const canvas =
        this.lumaCanvas ?? (this.lumaCanvas = document.createElement('canvas'))
      canvas.width = 16
      canvas.height = 9
      const context = canvas.getContext('2d', { willReadFrequently: true })
      if (!context) return
      context.drawImage(picture, 0, 0, 16, 9)
      const data = context.getImageData(0, 0, 16, 9).data
      let total = 0
      for (let i = 0; i < data.length; i += 4) {
        total += 0.2126 * data[i]! + 0.7152 * data[i + 1]! + 0.0722 * data[i + 2]!
      }
      const mean = total / (data.length / 4)
      const previous = this.lastFrameLuma
      this.lastFrameLuma = mean
      if (mean < 8 && previous > 40) {
        logDiag('warn', 'frame.black', undefined, {
          codec,
          key: keyframe ? 1 : 0,
          mean: Number(mean.toFixed(1)),
          before: Number(previous.toFixed(1)),
        })
        this.sendJson({
          type: 'client-log',
          text:
            `black frame codec=${codec} key=${keyframe ? 1 : 0} ` +
            `mean=${mean.toFixed(1)} before=${previous.toFixed(1)}`,
        })
      }
    } catch {
      // A frame that cannot be sampled must not break painting.
    }
  }

  /// Why a stream frame was not painted (rate-limited, for diagnosis).
  /// Forget the current stream reference chain. Pending frames are dropped and
  /// any decode callback still in flight becomes a no-op.
  private resetStreamSequence(): void {
    this.streamChain += 1
    this.streamPending = []
    this.clearStreamGapWait()
    this.lastStreamSeq = -1
    this.streamHasImage = false
    this.streamKeyframeWaitStarted = 0
    this.epochKeyframePendingAt = 0
  }

  /// Start a monotonic deadline; the timer checks it even if no more frames arrive.
  /// A recent host backpressure notice explains the gap locally, so it must not
  /// start the P2P fallback countdown. So must a fresh epoch hand-over: the
  /// host begins every new mode with a keyframe, and a gap before it arrives is
  /// the switch, not a broken path.
  private noteMissingStreamKeyframe(): void {
    const now = performance.now()
    if (
      this.lastBackpressureGapAt !== 0 &&
      now - this.lastBackpressureGapAt <= kBackpressureGapFreshMs
    ) {
      return
    }
    if (
      this.epochKeyframePendingAt !== 0 &&
      now - this.epochKeyframePendingAt <= kStreamEpochKeyframeGraceMs
    ) {
      return
    }
    if (this.streamKeyframeWaitStarted === 0) {
      this.streamKeyframeWaitStarted = now
    }
  }

  /// Probe a quiet pushed session explicitly. A static desktop can answer
  /// with an empty frame, while control messages alone do not prove video works.
  /// Never reconnects or falls back: no new picture keeps the viewer in
  /// connected.waiting; only transport/heartbeat silence disconnects.
  private checkP2pVideo(): void {
    if (this.transportPath !== 'p2p' || !this.foreground ||
        document.visibilityState !== 'visible' || this.wt?.isOpen) return
    const now = performance.now()
    const assessment = assessP2pVideo({
      now,
      transportPath: this.transportPath,
      streamKeyframeWaitStarted: this.streamKeyframeWaitStarted,
      lastBackpressureGapAt: this.lastBackpressureGapAt,
      lastFrameResponseAt: this.lastFrameResponseAt,
      videoProbeAt: this.videoProbeAt,
      keyframeWaitMs: kStreamKeyframeWaitMs,
      probeIntervalMs: kPingIntervalMs,
    })
    if (assessment.action === 'probe') {
      this.videoProbeAt = now
      if (!this.hasImage) this.requestKeyframeThrottled()
      this.sendRelayText({ type: 'request-frame' })
    }
  }

  private clearStreamGapWait(): void {
    if (this.streamGapTimer === null) return
    this.timers.clearTimeout(this.streamGapTimer)
    this.streamGapTimer = null
  }

  /// Hold a delta whose predecessor is missing. If the predecessor arrives
  /// within the window the queue is drained in order; otherwise the chain is
  /// given up and a keyframe re-anchors it.
  private bufferStreamFrame(item: PendingStreamFrame): void {
    if (
      this.streamPending.some(
        (pending) => pending.frame.frameSeq === item.frame.frameSeq,
      )
    ) {
      return
    }
    this.rejectStream('reorder', item.frame, item.tsUs)
    if (this.streamPending.length >= kStreamReorderMax) {
      this.giveUpStreamChain(item, 'gap')
      return
    }
    this.streamPending.push(item)
    this.streamPending.sort(
      (left, right) => left.frame.frameSeq - right.frame.frameSeq,
    )
    if (this.streamGapTimer !== null) return
    this.streamGapTimer = this.timers.setTimeout(() => {
      this.streamGapTimer = null
      const first = this.streamPending[0]
      this.streamPending = []
      if (first !== undefined) this.giveUpStreamChain(first, 'gap')
    }, kStreamReorderWaitMs)
  }

  /// Drop the whole chain and ask for a keyframe. Frames already buffered are
  /// useless: each of them references the missing picture.
  private giveUpStreamChain(
    item: PendingStreamFrame,
    reason: string,
  ): void {
    this.clearStreamGapWait()
    this.streamPending = []
    this.streamChain += 1
    this.rejectStream(reason, item.frame, item.tsUs)
    this.streamHasImage = false
    this.lastStreamSeq = -1
    this.streamDecoderFor(item.frame).close()
    this.noteMissingStreamKeyframe()
    this.requestKeyframeThrottled()
  }

  /// Decode every buffered frame that is now contiguous with the accepted
  /// sequence, in order.
  private drainStreamPending(): void {
    for (;;) {
      const index = this.streamPending.findIndex(
        (item) => item.frame.frameSeq === this.lastStreamSeq + 1,
      )
      if (index < 0) break
      const item = this.streamPending.splice(index, 1)[0]!
      this.lastStreamSeq = item.frame.frameSeq
      if (item.frame.frameSeq > this.latestFrameSeq) {
        this.latestFrameSeq = item.frame.frameSeq
      }
      this.submitStreamFrame(item)
    }
    // Anything at or below the accepted sequence is a duplicate/late frame.
    this.streamPending = this.streamPending.filter(
      (item) => item.frame.frameSeq > this.lastStreamSeq,
    )
    if (this.streamPending.length === 0) this.clearStreamGapWait()
  }

  /// Feed one accepted stream frame to WebCodecs. Frames are submitted in
  /// capture order; WebKit only emits a picture once the next chunk (or a
  /// flush) arrives, so waiting for each output before submitting the next
  /// would deadlock, and painting as promises resolve keeps them ordered.
  private submitStreamFrame(item: PendingStreamFrame): void {
    const { frame, bytes, keyframe, accessUnit, streamCodecKey } = item
    // Only pixels actually handed to the decoder count as applied; a buffered
    // frame can still be given up on.
    this.noteApplied(frame, item.tsUs)
    this.lastStreamTsUs = item.tsUs
    const decoder = this.streamDecoderFor(frame)
    const chain = this.streamChain
    this.queueFrameWork(
      async () => {
        if (chain !== this.streamChain) return
        void decoder
          .decode(accessUnit, keyframe)
          .then((picture) => {
            if (picture === null) {
              // Behind, broken, or a delta with no reference: only a keyframe
              // brings the stream back. A newer chain must not be reset by an
              // old callback.
              if (
                chain === this.streamChain &&
                !this.disabledStreamCodecs.has(streamCodecKey)
              ) {
                this.streamHasImage = false
                this.lastStreamSeq = -1
                this.streamPending = []
                this.requestKeyframeThrottled()
              }
              return
            }
            if (chain !== this.streamChain) {
              picture.close()
              return
            }
            this.noteFrameLuma(picture, streamCodecKey, keyframe)
            this.lastStreamPaintAt = performance.now()
            // Same measurement on the stream path: the decoder produced the
            // picture, so the frame's remaining age is what the page can see.
            noteFrameAge(Date.now(), item.tsUs)
            try {
              this.noteFramePainted(frame.frameSeq)
              this.handlers.onFrame?.(frame, bytes, [picture])
            } finally {
              picture.close()
            }
          })
          .catch(() => undefined)
      },
      () => {
        if (chain !== this.streamChain) return
        this.handlers.onFrameDropped?.()
        this.streamHasImage = false
        this.lastStreamSeq = -1
        this.streamPending = []
        this.streamChain += 1
        decoder.close()
        this.requestKeyframeThrottled()
      },
    )
  }

  private rejectStream(reason: string, frame: Frame, tsUs = 0): void {
    const waitingReason: ViewerWaitingReason =
      reason === 'no-image' || reason === 'no-keyframe' ||
      reason === 'late-keyframe'
        ? 'keyframe'
        : reason === 'reorder'
          ? 'reorder'
          : reason === 'gap'
            ? 'gap'
            : 'dropped'
    this.viewer.noteWaiting(performance.now(), waitingReason)
    const now = performance.now()
    if (now - this.lastStreamRejectLog < 1000) return
    this.lastStreamRejectLog = now
    const age = Math.round(this.frameAgeMs(tsUs))
    logDiag('warn', 'stream.reject', reason, {
      codec: frame.codec,
      key: (frame.flags & FrameFlag.keyframe) !== 0 ? 1 : 0,
      seq: frame.frameSeq,
      ageMs: age,
    })
    this.sendJson({
      type: 'client-log',
      text:
        `stream reject ${reason} codec=${frame.codec} key=` +
        `${(frame.flags & FrameFlag.keyframe) !== 0 ? 1 : 0} ` +
        `seq=${frame.frameSeq} age=${age}`,
    })
  }

  /// A non-stream picture was shown: the stream's reference chain no longer
  /// matches what is on screen.
  private forgetStreamPicture(): void {
    this.streamHasImage = false
    this.lastStreamSeq = -1
    this.lastStreamCodecKey = ''
  }

  /// The decoder that handles a low-delay stream frame.
  private streamDecoderFor(
    frame: Frame,
  ): VpxStreamDecoder | H264StreamDecoder {
    if (frame.codec === Codec.h264Stream) return this.h264
    return this.vpxDecoder(
      frame.codec === Codec.vp9Stream
        ? 'vp9'
        : frame.codec === Codec.av1Stream
          ? 'av1'
          : 'vp8',
    )
  }

  private requestKeyframeThrottled(): void {
    const now = performance.now()
    if (now - this.lastKeyframeRequest < 300) return
    this.lastKeyframeRequest = now
    this.requestKeyframe()
  }

  /// Ask for a keyframe because a stream chain has no picture. The first
  /// report of a chain always asks, even inside the throttle window: a viewer
  /// that just joined, switched codecs or lost the keyframe gets exactly one
  /// immediate repair request per chain, then the normal throttle keeps a
  /// burst of rejected deltas from becoming a keyframe storm.
  private requestKeyframeForMissingStream(): void {
    this.viewer.noteWaiting(performance.now(), 'keyframe')
    if (
      shouldForceMissingStreamRequest(
        this.streamChain,
        this.streamBootKeyframeChain,
      )
    ) {
      this.streamBootKeyframeChain = this.streamChain
      this.lastKeyframeRequest = performance.now()
      this.requestKeyframe()
      return
    }
    this.requestKeyframeThrottled()
  }

  private stopPing(): void {
    if (this.pingTimer !== null) {
      this.timers.clearInterval(this.pingTimer)
      this.pingTimer = null
    }
  }

  /// Control that must pass through the local core's path routing. The RTC
  /// data channel and WebTransport bypass it; the WebSocket does not.
  private sendRelayText(payload: Record<string, unknown>): void {
    if (this.ws !== null && this.ws.readyState === WebSocket.OPEN) {
      this.sendJson(payload, true)
      return
    }
    this.sendJson(payload)
  }

  /// One whole MOLK packet on the active transport.
  private sendRawPacket(packet: ArrayBuffer | Uint8Array): void {
    if (this.wt !== null && this.wt.isOpen) {
      const bytes = packet instanceof Uint8Array ? packet : new Uint8Array(packet)
      // packet_type::file_data = 0x12: file chunks take the dedicated stream.
      if (bytes.length > 5 && bytes[5] === 0x12 && this.wt.sendFile(bytes)) {
        return
      }
      this.wt.sendBinary(bytes)
      return
    }
    if (!this.ws || this.ws.readyState !== WebSocket.OPEN) return
    this.ws.send(packet as BufferSource)
  }

  /// Brings up a WebTransport session and moves the client onto it.
  ///
  /// The socket stays alive until the host answers the hello sent over the new
  /// session: if anything fails, the page simply keeps using the socket.
  private async startWebTransport(
    welcome: Welcome,
    host: string,
    token: string,
  ): Promise<void> {
    const info = welcome.webtransport
    if (this.wt !== null || this.wtPending || this.wtConnecting ||
        this.wtDisabled) return
    if (info === undefined) return
    if (!webTransportSupported()) return
    const hash = fingerprintBytes(info.sha256)
    if (hash === null) return
    const url = `https://${formatHost(host)}:${info.port}/wt`
    let transport: WtTransport | null = null
    this.wtConnecting = true
    try {
      transport = await WtTransport.connect(url, hash, {
        onText: (text) => this.handleText(text),
        onBinary: (data) =>
          this.handleBinary(
            data.buffer.slice(
              data.byteOffset,
              data.byteOffset + data.byteLength,
            ) as ArrayBuffer,
          ),
        onClose: () => this.fallBackToSocket('webtransport closed'),
        onError: () => this.fallBackToSocket('webtransport failed'),
      })
    } finally {
      this.wtConnecting = false
    }
    if (transport === null) return
    this.wtPending = true
    this.wt = transport
    const capabilities = this.helloCapabilityFields()
    const hello: Record<string, unknown> = {
      type: 'hello',
      token,
      intent: this.intent,
      ...capabilities.flat,
      capabilities: capabilities.capabilities,
      client: 'molink-web',
      protocol: PROTOCOL_VERSION,
    }
    if (this.resumeToken !== '') hello.session = this.resumeToken
    // Only sent when the user supplied one; a host without two-factor ignores
    // the field, so leaving it out keeps a normal login byte-identical.
    const totp = this.lastConnect?.totp ?? ''
    if (totp !== '') hello.totp = totp
    transport.sendText(JSON.stringify(hello))
    // The file stream is a second byte pipe with its own channel tag; a
    // transfer on it never queues behind control messages.
    void transport.openFileStream()
  }

  /// Moves the page back onto the socket after the WebTransport session died.
  ///
  /// WebTransport replaces the socket, so losing it used to end the session
  /// outright. The socket door is still there: reopen it with the resume
  /// token (no new code needed) and stay on it -- a flapping WebTransport
  /// endpoint must not trade the session back and forth.
  private fallBackToSocket(reason: string): void {
    if (this.closedByUser) return
    if (this.wt === null && !this.wtPending) return
    logDiag('warn', 'transport.fallback', reason, {
      to: 'websocket',
      pending: this.wtPending,
    })
    const transport = this.wt
    const wasPending = this.wtPending
    this.wt = null
    this.wtPending = false
    this.wtDisabled = true
    if (transport !== null) transport.close()

    // The WebTransport never took over: the socket is still open and live,
    // so falling back is just dropping the attempt.
    if (wasPending && this.ws !== null &&
        this.ws.readyState === WebSocket.OPEN) {
      return
    }
    if (this.lastConnect === null) {
      this.handlers.onPhase?.('disconnected', reason)
      return
    }
    this.handlers.onPhase?.('connecting', reason)
    this.retryAttempts = 0
    this.openSocket()
  }

  /// Drops the socket after the WebTransport session took over.
  private retireSocket(): void {
    const ws = this.ws
    this.ws = null
    if (ws !== null && ws.readyState <= WebSocket.OPEN) {
      ws.close(1000, 'switched to webtransport')
    }
  }

  private sendJson(payload: Record<string, unknown>, viaSocket = false): void {
    const text = JSON.stringify(payload)
    // Control prefers the WebRTC data channel once it is up: it rides the same
    // encrypted path as the video track and is not queued behind file bytes on
    // the relay socket. Signaling stays on the socket -- it is what brings the
    // channel up in the first place.
    if (!viaSocket && this.wt !== null && this.wt.isOpen) {
      this.wt.sendText(text)
      return
    }
    const channel = this.rtcChannel
    if (!viaSocket && channel !== null && channel.readyState === 'open') {
      try {
        channel.send(text)
        return
      } catch {
        // Fall through to the socket.
      }
    }
    if (!this.ws || this.ws.readyState !== WebSocket.OPEN) return
    this.ws.send(text)
  }
}

