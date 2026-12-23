import { formatHost } from './net'
import { clipboardRangeQuery } from './clipboard-lazy'
import type {
  PortMapping,
  PortmapCreateInput,
  PortmapPreset,
} from './portmap'
import type { SessionType } from './session-type'

export interface DeviceCapabilities {
  screen_capture: boolean
  input_injection: boolean
  clipboard: boolean
  /// The local core can mount remote clipboard files with FUSE and relay
  /// range reads, so copying on the host transfers no bytes.
  clipboard_virtual?: boolean
  /// The host has a loopback audio source and can stream its sound.
  audio?: boolean
}

export interface AuthCode {
  mode: 'single' | 'multi'
  value: string
  remaining: number
  uses: number
  long_term_set: boolean
  /// Whether each temporary mode may be used at all.
  single_enabled?: boolean
  multi_enabled?: boolean
}

export interface DeviceInfo {
  device_id: string
  device_name?: string
  avatar?: string
  platform?: string
  token: string
  service: string
  product: string
  version: string
  protocol: number
  host: string
  port: number
  capabilities: DeviceCapabilities
  /// Capture backend in the same shape `/api/state` and `/api/info` use:
  /// `available` is false on the synthetic frame source, `backend`/`note`
  /// repeat `/healthz`'s `services.capture` / `services.capture_note`, so the
  /// home page's screen chip can name what it grabs with (or why it cannot)
  /// before any session exists.
  capture?: { available?: boolean; backend?: string; note?: string }
  /// Monitor layout in the same shape `/api/stats` carries: count, captured
  /// monitor size and the display list. Lets the home page show resolution and
  /// monitor count on the capture chip before any session exists.
  display?: {
    count?: number
    current?: number
    width?: number
    height?: number
    scale?: number
    items?: unknown[]
  }
  /// Input injection backend in the same shape `/api/state` and `/api/info`
  /// use: `backend`/`note` repeat `/healthz`'s `services.input` /
  /// `services.input_note`, and `available` is false when the backend cannot
  /// reach the desktop, so the home page's input chip can name it (or say why
  /// it cannot inject) before any session exists.
  input?: { available?: boolean; backend?: string; note?: string }
  /// Loopback audio in the same shape `/api/state` and `/api/info` use:
  /// `backend` and `note` repeat `/healthz`'s `services.audio` /
  /// `services.audio_note`, so the home page can name the backend (or explain
  /// the missing audio) before any session exists.
  audio?: { available?: boolean; backend?: string; note?: string }
  /// Clipboard backend in the same shape `/api/state` and `/api/info` use:
  /// `backend` and `note` repeat `/healthz`'s `services.clipboard` /
  /// `services.clipboard_note`, so the home page's clipboard chip can name the
  /// backend (or explain why sync is off) before any session exists.
  clipboard?: { available?: boolean; backend?: string; note?: string }
  addresses?: string[]
  /// Address-family policy in the same shape `/api/settings` uses.
  network?: NetworkSettings
  code?: AuthCode
}

export type FamilyPreference = 'auto' | 'ipv6' | 'ipv4'

export interface NetworkSettings {
  ipv6_enabled: boolean
  family_preference: FamilyPreference
}

export interface AccessRequest {
  id: number
  peer_ip: string
  name: string
  client: string
  created_ms: number
}

export interface ServerInfo {
  url: string
  custom_url?: string
  default_url?: string
  using_default?: boolean
  enabled: boolean
  registered: boolean
  online: boolean
  domain?: string
  domain_valid?: boolean
  device_id: string
  display_id: string
  /// The one ID every screen shows and copies. The core derives it from the
  /// directory status; absent on an older core, so readers fall back to
  /// display_id, then device_id.
  public_id?: string
  /// Structured registration failure, e.g.
  /// `id.register failed status=409 code=device_limit retry_in=30s attempt=3`.
  last_error: string
  /// ISO-8601 UTC timestamp of last_error; cleared after a successful attempt.
  last_error_at?: string
  /// Consecutive ID-registration failures; 0 after success.
  consecutive_failures?: number
}

export interface ServerConfig extends ServerInfo {
  invite: string
  ca: string
}

/// The ID to show and copy. One function for every screen: the core's
/// `public_id` wins, then the display form, then the raw device id. A screen
/// that picked its own field is how the home page and the settings page came
/// to show different IDs.
///
/// Any state that carries the three id fields qualifies -- `/api/state`
/// answers `ServerState`, which carries the device id but not the directory
/// fields, and the auth screen shows the same ID from it.
export function publicDeviceId(
  info?: { public_id?: string; display_id?: string; device_id?: string } | null,
): string {
  if (!info) return ''
  return info.public_id || info.display_id || info.device_id || ''
}

export interface DeviceLookup {
  id: string
  display_id: string
  name: string
  online: boolean
  address: string
  peer_ip: string
  port: number
  version: string
  platform?: string
  avatar?: string
}

export interface PeerStatus {
  id: string
  display_id: string
  name: string
  platform?: string
  avatar?: string
  online: boolean
  last_seen_ms: number
}

export interface DomainDevice {
  id: string
  display_id: string
  name: string
  platform?: string
  avatar?: string
  host: string
  port: number
  online: boolean
  last_seen_ms: number
}

export interface DomainConfig {
  domain: string
  domain_valid: boolean
}

export interface DomainList {
  domain: string
  domain_valid: boolean
  devices: DomainDevice[]
}

export interface SavedDevicePreference {
  key: string
  id?: string
  host: string
  port: number
  label: string
  platform?: string
  avatar?: string
  token?: string
  savedAt: number
}

export interface RecentPreference {
  host: string
  port: number
  label: string
  at: number
  token?: string
  id?: string
  platform?: string
  avatar?: string
}

export interface UiPreferences {
  uiMode?: 'simple' | 'advanced'
  /// UI language; mirrored here so the native Windows shell can localize its
  /// tray menu without reading the WebView localStorage.
  language?: string
  savedDevices?: SavedDevicePreference[]
  recents?: RecentPreference[]
  /// Notes shared by device name (normalized name -> note).
  deviceNotes?: Record<string, string>
  /// Last values typed into the simple connect form.
  connectDraft?: { input: string; code: string }
  /// Whether reconnect credentials are persisted at all.
  rememberDevice?: boolean
  /// The remembered first-use answer to the combo-forwarding dialog. Kept in
  /// ui.json so the native shell (whose origin changes every launch) does not
  /// ask again.
  comboForwardAsked?: 'enabled' | 'declined'
  /// Whether the hidden input may use the local IME and send committed text.
  localIme?: boolean
  /// Default picture preset for a new session (viewer-side only).
  defaultPreset?: string
  /// Viewer-owned presets keyed by `molink.preset.<host>:<port>`. Written by
  /// the native shell through ui.json so a restarted viewer keeps each
  /// device's tier even though the core's origin changes every launch.
  presets?: Record<string, { preset: string; fps?: number; updatedAt?: number }>
  /// Advanced画质 mode switch (viewer-global).
  advancedQuality?: boolean
  /// Advanced parameters keyed by `molink.advanced.<host>:<port>`.
  advanced?: Record<
    string,
    {
      fps: number
      quality: number
      bitrateKbps: number
      rateMode: string
      format: string
      chroma: string
      codec: string
    }
  >
  /// Host session tokens keyed by `molink.session.<host>:<port>`. Written by
  /// the native shell through ui.json so a restarted client can reconnect
  /// without spending another verification code.
  sessions?: Record<string, { token: string; savedAt: number }>
  /// Remembered answer for closing a window with multiple session tabs.
  windowCloseBehavior?: 'tray' | 'tab' | 'all'
  /// Whether closing a window with two or more session tabs asks first.
  askOnCloseMultiple?: boolean
}

export interface ServerState {
  service: string
  product: string
  version: string
  protocol: number
  device_id: string
  local: boolean
  locked: boolean
  allow_access_requests: boolean
  access_requests?: AccessRequest[]
  lock_timeout: number
  open_sessions: number
  host: string
  port: number
  bound_port: number
  tcp_port: number
  udp_port: number
  restart_required: boolean
  device_name?: string
  avatar?: string
  platform?: string
  /// Host desktop session. Absent on an older core, which behaves like
  /// unknown.
  session_type?: SessionType
  /// Active capture backend ("wayland-portal", "x11-shm", "synthetic").
  /// `available` is false when the host is on its synthetic frame source;
  /// `note` repeats `/healthz`'s `services.capture_note` (why it fell back).
  capture?: { available?: boolean; backend?: string; note?: string }
  /// Monitor layout, same shape `/api/stats` and `/api/device` carry.
  display?: {
    count?: number
    current?: number
    width?: number
    height?: number
    scale?: number
    items?: unknown[]
  }
  /// Active input backend ("wayland-portal", "xtest", ...). The two differ
  /// when screen sharing was granted but remote control was not. `available`
  /// is false when the backend cannot reach the desktop and `note` repeats
  /// `/healthz`'s `services.input_note` (the reason).
  input?: { available?: boolean; backend?: string; note?: string }
  /// Clipboard backend, availability and the reach-or-reason note: the same
  /// shape /api/device and /api/info use, with `backend` repeated from
  /// /healthz's `services.clipboard` ("disabled" on --no-clipboard, "none"
  /// without a backend) and `note` from `services.clipboard_note`.
  clipboard?: { available?: boolean; backend?: string; note?: string }
  /// Host loopback audio. `backend` and `note` repeat `/healthz`'s
  /// `services.audio` / `services.audio_note`, so the page can explain a
  /// missing audio control before any session exists.
  audio?: { available?: boolean; backend?: string; note?: string }
  allow_remote_access?: boolean
  /// This core refuses every outbound session except a loopback
  /// self-connection. Optional so an older core (no field) renders normally.
  host_only?: boolean
  server?: ServerInfo
}

export interface LoginResult {
  ok: boolean
  session_token: string
  device_id: string
  service: string
  version: string
  protocol: number
  local: boolean
  lock_timeout: number
}

export interface CoreInfo {
  device_id?: string
  service: string
  product: string
  version: string
  protocol: number
  capabilities: DeviceCapabilities
  /// Monitor layout, same shape `/api/state` and `/api/device` carry.
  display?: {
    count?: number
    current?: number
    width?: number
    height?: number
    scale?: number
    items?: unknown[]
  }
  /// Input injection backend and the host's reason when it cannot inject
  /// (same values as `/healthz`'s `services.input` / `services.input_note`).
  input?: { backend: string; available: boolean; note?: string }
  /// Clipboard backend and the reach-or-reason note: what it bridges in this
  /// session, or why it is off (same values as `/healthz`'s
  /// `services.clipboard` / `services.clipboard_note`).
  clipboard?: { backend: string; available: boolean; note?: string }
  sessions: number
}

export class ApiError extends Error {
  readonly status: number
  readonly code: string
  /// Optional machine-readable detail (e.g. the `reason` on
  /// `bad_download_root`). Empty when the endpoint does not send one.
  readonly reason: string
  /// 1-based position of the offending token for list-valued settings
  /// (`invalid_ip_allowlist`). Zero when the failure is not entry-specific.
  readonly entry: number

  constructor(status: number, code: string, reason = '', entry = 0) {
    super(code)
    this.status = status
    this.code = code
    this.reason = reason
    this.entry = entry
  }
}

/// The core answers `loopback_only` when a setting may only be changed on the
/// host machine itself (codes, directory registration, service install). It is
/// a 403, but it is not an authentication failure: the settings page shows a
/// "host machine only" note next to the control instead of an error.
export function isLoopbackOnlyError(caught: unknown): boolean {
  return (
    caught instanceof ApiError &&
    caught.status === 403 &&
    caught.code === 'loopback_only'
  )
}

const params = new URLSearchParams(window.location.search)
/// Per-launch token injected by the desktop shell. The core requires it for
/// loopback UI/state/device access when allow_web_client is off.
const clientToken = params.get('client') ?? ''

/// Base URL of the local core. Three cases: shell/Vite pass host+port in the
/// query, the page itself is served by the core, or we fall back to the
/// default port.
export function coreBaseUrl(): string {
  const host = params.get('host')
  const port = params.get('port')
  const securePage = window.location.protocol === 'https:'
  const sameHost =
    host !== null &&
    (host === window.location.hostname || host === '127.0.0.1' ||
     host === 'localhost')
  const scheme = securePage && sameHost ? 'https' : 'http'
  if (host && port) return `${scheme}://${formatHost(host)}:${port}`
  if (window.location.port && window.location.port !== '1420') {
    return window.location.origin
  }
  const fallbackPort = port ?? '28418'
  return `http://127.0.0.1:${fallbackPort}`
}

async function request<T>(
  path: string,
  init: RequestInit = {},
  token?: string,
): Promise<T> {
  const headers = new Headers(init.headers)
  if (token) headers.set('Authorization', `Bearer ${token}`)
  if (clientToken) headers.set('X-MoLink-Client', clientToken)
  const response = await fetch(`${coreBaseUrl()}${path}`, {
    ...init,
    headers,
    cache: 'no-store',
  })
  if (!response.ok) {
    let code = ''
    let reason = ''
    let entry = 0
    try {
      const body = (await response.json()) as {
        code?: string
        error?: string
        reason?: string
        entry?: number
      }
      code = body.code ?? body.error ?? ''
      reason = body.reason ?? ''
      if (typeof body.entry === 'number' && Number.isInteger(body.entry)) {
        entry = body.entry
      }
    } catch {
      code = ''
    }
    throw new ApiError(
      response.status,
      code || `http_${response.status}`,
      reason,
      entry > 0 ? entry : 0,
    )
  }
  if (response.status === 204) return undefined as T
  return (await response.json()) as T
}

export function fetchState(): Promise<ServerState> {
  return request<ServerState>('/api/state')
}

export async function fetchDeviceInfo(): Promise<DeviceInfo> {
  return request<DeviceInfo>('/api/device')
}

export function login(token: string): Promise<LoginResult> {
  return request<LoginResult>('/api/login', { method: 'POST' }, token)
}

export function fetchInfo(token: string): Promise<CoreInfo> {
  return request<CoreInfo>('/api/info', {}, token)
}

export function postActivity(token: string): Promise<void> {
  return request<void>('/api/activity', { method: 'POST' }, token)
}

export function postUiState(
  token: string,
  client: string,
  sessions: number,
): Promise<void> {
  const query = new URLSearchParams({
    client,
    sessions: String(sessions),
  })
  return request<void>(
    `/api/ui-state?${query.toString()}`,
    { method: 'POST' },
    token,
  )
}

export interface Av1Device {
  id: string
  name: string
  hardware: boolean
  available: boolean
  detail?: string
}

export interface Av1Effective {
  speed: string
  enc_mode: number
  threads: number
  qp: number
  max_area_percent: number
  hardware?: boolean
}

export interface Av1Encoder {
  id: string
  name: string
  hardware: boolean
  available: boolean
  av1: boolean
  h264: boolean
  vp9: boolean
  vp8: boolean
}

export interface Av1Settings {
  available: boolean
  enabled: boolean
  /// AV1 carries the whole picture; tiles are only a fallback.
  full_frame: boolean
  device: string
  speed: 'auto' | 'fast' | 'balanced' | 'quality'
  qp: number
  max_area_percent: number
  threads: number
  keyframe_interval_seconds: number
  /// Percentage of the screen that must move before the stream takes over.
  stream_enter_percent?: number
  /// "auto" keeps the hardware-first ladder; a pinned codec wins when every
  /// viewer can decode it.
  codec_preference?: string
  /// Video path: stream / tiles (no adaptive mixing).
  video_mode?: string
  devices: Av1Device[]
  /// What this host can actually encode right now. Used by the codec picker
  /// to name an encoder this build/machine does not have.
  encoders?: Av1Encoder[]
  active_quality?: string
  effective?: Av1Effective
}

export interface Av1SettingsUpdate {
  enabled?: boolean
  full_frame?: boolean
  device?: string
  speed?: Av1Settings['speed']
  qp?: number
  max_area_percent?: number
  threads?: number
  keyframe_interval_seconds?: number
  stream_enter_percent?: number
  stream_codec?: string
  video_mode?: string
}

export function fetchAv1Settings(token: string): Promise<Av1Settings> {
  return request<Av1Settings>('/api/encoding', {}, token)
}

export function postAv1Settings(
  token: string,
  update: Av1SettingsUpdate,
): Promise<Av1Settings> {
  const query = new URLSearchParams()
  if (update.enabled !== undefined) {
    query.set('enabled', update.enabled ? '1' : '0')
  }
  if (update.full_frame !== undefined) {
    query.set('full_frame', update.full_frame ? '1' : '0')
  }
  if (update.device !== undefined) query.set('device', update.device)
  if (update.speed !== undefined) query.set('speed', update.speed)
  if (update.qp !== undefined) query.set('qp', String(update.qp))
  if (update.max_area_percent !== undefined) {
    query.set('max_area_percent', String(update.max_area_percent))
  }
  if (update.threads !== undefined) {
    query.set('threads', String(update.threads))
  }
  if (update.keyframe_interval_seconds !== undefined) {
    query.set(
      'keyframe_interval_seconds',
      String(update.keyframe_interval_seconds),
    )
  }
  if (update.stream_enter_percent !== undefined) {
    query.set('stream_enter_percent', String(update.stream_enter_percent))
  }
  if (update.stream_codec !== undefined) {
    query.set('stream_codec', update.stream_codec)
  }
  if (update.video_mode !== undefined) {
    query.set('video_mode', update.video_mode)
  }
  return request<Av1Settings>(
    `/api/encoding?${query.toString()}`,
    { method: 'POST' },
    token,
  )
}

export interface NetworkPorts {
  tcp_port: number
  udp_port: number
  bound_port: number
  restart_required: boolean
}

export function postNetworkPorts(
  token: string,
  tcp: number,
  udp: number,
): Promise<NetworkPorts> {
  return request<NetworkPorts>(
    `/api/network?tcp=${tcp}&udp=${udp}`,
    { method: 'POST' },
    token,
  )
}

export interface DiscoveredPeer {
  device_id: string
  name: string
  host: string
  port: number
  last_seen_ms: number
  platform?: string
}

export interface DiscoveryResult {
  enabled: boolean
  devices: DiscoveredPeer[]
}

export function fetchDiscovery(token: string): Promise<DiscoveryResult> {
  return request<DiscoveryResult>('/api/discovery', {}, token)
}

export interface SecuritySettings {
  server_enabled?: boolean
  allow_remote_access: boolean
  allow_web_client: boolean
  discovery_enabled: boolean
  allow_access_requests: boolean
  /// Fan a host clipboard change out to every viewer when no viewer is the
  /// active one. Off by default; the host stores it as
  /// allow_sync_between_sessions.
  allow_sync_between_sessions?: boolean
  encrypt_remote?: boolean
  encrypt_lan?: boolean
  /// Skip the directory's certificate check. Off by default; only meant for
  /// a server whose certificate the system trust store does not know.
  server_insecure_tls?: boolean
  stun_server?: string
  /// Address-family policy: whether IPv6 may be used at all, and which
  /// family is dialled first.
  network?: NetworkSettings
  /// Whitespace-separated CIDR list for incoming peers. Empty means no
  /// restriction; loopback is always allowed.
  ip_allowlist?: string
  device_name: string
  long_term_code: string
  /// Host audio send quality: 48 kHz stereo, 24 kHz mono or 16 kHz mono.
  audio_quality?: 'high' | 'balanced' | 'low'
  /// Allow this host to open port-mapping tunnels for a viewer. Off by
  /// default; the core reads it on every forward-open.
  port_forward_enabled?: boolean
  /// Allow viewers to open a remote terminal on this host. Off by default:
  /// the terminal is a shell as the host user, so it is opt-in.
  terminal_enabled?: boolean
  /// Include the host pointer in the stream. Off by default: the viewer keeps
  /// its own cursor, which does not wait for a frame.
  show_remote_cursor?: boolean
  /// Storage root for files received from remote devices. The GET response
  /// carries the effective path (the stored choice, or the platform default).
  /// A new root applies to the next transfer; running transfers keep their
  /// destination.
  download_root?: string
  /// The platform default, shown when the user wants to reset the choice.
  download_root_default?: string
  /// Keys whose stored value changed but only a core restart can apply
  /// (listener/TLS changes, plus Wayland's portal cursor mode). Empty when
  /// everything is live.
  restart_required: string[]
}

/// Reads the restart key list defensively: an older core answered
/// `restart_required: false` on /api/settings, which means "no restart needed".
export function restartRequiredKeys(
  settings: Pick<SecuritySettings, 'restart_required'> | null | undefined,
): string[] {
  const value = settings?.restart_required as unknown
  if (!Array.isArray(value)) return []
  return value.filter((key): key is string => typeof key === 'string')
}

export interface TwoFactorStatus {
  enabled: boolean
  /// `otpauth://` URI for the authenticator app, present while a secret is
  /// waiting to be confirmed.
  uri: string
  issuer: string
  account: string
}

export function fetchTwoFactor(token: string): Promise<TwoFactorStatus> {
  return request<TwoFactorStatus>('/api/2fa', {}, token)
}

/// Confirms the secret with a code from the authenticator app.
export function enableTwoFactor(
  token: string,
  code: string,
): Promise<{ ok: boolean; enabled: boolean }> {
  return request('/api/2fa/enable', {
    method: 'POST',
    headers: { 'Content-Type': 'application/json' },
    body: JSON.stringify({ code }),
  }, token)
}

/// Turning it off needs a current code or the long-term password.
export function disableTwoFactor(
  token: string,
  credential: string,
): Promise<{ ok: boolean }> {
  return request('/api/2fa/disable', {
    method: 'POST',
    headers: { 'Content-Type': 'application/json' },
    body: JSON.stringify({ credential }),
  }, token)
}

export function fetchSettings(token: string): Promise<SecuritySettings> {
  return request<SecuritySettings>('/api/settings', {}, token)
}

export function postSettings(
  token: string,
  values: {
    allowRemote?: boolean
    allowWeb?: boolean
    discovery?: boolean
    allowAccessRequests?: boolean
    syncBetweenSessions?: boolean
    encryptRemote?: boolean
    encryptLan?: boolean
    name?: string
    stunServer?: string
    ipAllowlist?: string
    audioQuality?: 'high' | 'balanced' | 'low'
    /// Only sent when the caller changes it, so the other settings keep their
    /// current values.
    portForwardEnabled?: boolean
    terminalEnabled?: boolean
    showRemoteCursor?: boolean
    ipv6Enabled?: boolean
    familyPreference?: FamilyPreference
  },
): Promise<SecuritySettings> {
  // Only send what the caller changes: the core treats an absent flag as
  // "keep the current value", while sending `0` would switch it off.
  const query = new URLSearchParams()
  if (values.allowRemote !== undefined) {
    query.set('allow_remote', values.allowRemote ? '1' : '0')
  }
  if (values.allowWeb !== undefined) {
    query.set('allow_web', values.allowWeb ? '1' : '0')
  }
  if (values.discovery !== undefined) {
    query.set('discovery', values.discovery ? '1' : '0')
  }
  if (values.allowAccessRequests !== undefined) {
    query.set('access_requests', values.allowAccessRequests ? '1' : '0')
  }
  if (values.name !== undefined) query.set('name', values.name)
  if (values.syncBetweenSessions !== undefined) {
    query.set('sync_between_sessions', values.syncBetweenSessions ? '1' : '0')
  }
  if (values.encryptRemote !== undefined) {
    query.set('encrypt_remote', values.encryptRemote ? '1' : '0')
  }
  if (values.encryptLan !== undefined) {
    query.set('encrypt_lan', values.encryptLan ? '1' : '0')
  }
  if (values.stunServer !== undefined) query.set('stun', values.stunServer)
  if (values.ipAllowlist !== undefined) {
    query.set('ip_allowlist', values.ipAllowlist)
  }
  if (values.audioQuality !== undefined) {
    query.set('audio_quality', values.audioQuality)
  }
  if (values.portForwardEnabled !== undefined) {
    query.set(
      'port_forward_enabled',
      values.portForwardEnabled ? '1' : '0',
    )
  }
  if (values.terminalEnabled !== undefined) {
    query.set('terminal_enabled', values.terminalEnabled ? '1' : '0')
  }
  if (values.showRemoteCursor !== undefined) {
    query.set('show_remote_cursor', values.showRemoteCursor ? '1' : '0')
  }
  if (values.ipv6Enabled !== undefined) {
    query.set('net_ipv6_enabled', values.ipv6Enabled ? '1' : '0')
  }
  if (values.familyPreference !== undefined) {
    query.set('net_family_preference', values.familyPreference)
  }
  return request<SecuritySettings>(
    `/api/settings?${query.toString()}`,
    { method: 'POST' },
    token,
  )
}

/// Changes only the storage root. The core validates the path and answers
/// `bad_download_root` (with a `reason`) instead of persisting an unusable one.
/// The other settings are untouched because an absent query parameter falls
/// back to its current value.
export function postDownloadRoot(
  token: string,
  root: string,
): Promise<SecuritySettings> {
  const query = new URLSearchParams({ download_root: root })
  return request<SecuritySettings>(
    `/api/settings?${query.toString()}`,
    { method: 'POST' },
    token,
  )
}

export interface WindowsSession {
  id: number
  state: number
  station: string
  user: string
}

export interface WindowsSessionsResult {
  ok: boolean
  available?: boolean
  error?: string
  sessions?: WindowsSession[]
}

export function fetchWindowsSessions(
  token: string,
): Promise<WindowsSessionsResult> {
  return request<WindowsSessionsResult>('/api/windows/sessions', {}, token)
}

export function postWindowsSession(
  token: string,
  action: 'switch' | 'kick',
  id: number,
): Promise<{ ok: boolean; error?: string }> {
  return request<{ ok: boolean; error?: string }>(
    `/api/windows/session/${action}?id=${id}`,
    { method: 'POST' },
    token,
  )
}

export interface ServiceStatus {
  available: boolean
  installed: boolean
  running: boolean
  desired: boolean
  platform?: string
  autostart?: boolean
  /// Windows: the ImagePath the service is actually registered with.
  path?: string
  /// Windows: where this build expects the helper binary.
  expected?: string
  /// Windows: `path` is wrong, or the binary it names is missing.
  stale?: boolean
  /// Windows: the core already has administrator rights, so no UAC prompt.
  elevated?: boolean
  error?: string
}

export function fetchServiceStatus(token: string): Promise<ServiceStatus> {
  return request<ServiceStatus>('/api/service/status', {}, token)
}

export function postServiceAction(
  token: string,
  action: 'install' | 'uninstall' | 'start' | 'stop' | 'restart',
): Promise<{ ok: boolean; error?: string }> {
  return request<{ ok: boolean; error?: string }>(
    `/api/service/${action}`,
    { method: 'POST' },
    token,
  )
}

/// Channel booleans are what the session negotiated, not health flags: false
/// means the viewer never asked for that channel (or the host refused it).
export interface HostStatsChannels {
  video: boolean
  audio: boolean
  input: boolean
  clipboard: boolean
  files: boolean
  chat: boolean
  terminal: boolean
}

export interface HostStatsViewer {
  paint_fps: number
  dropped: number
  rx_rate: number
  rtt_ms: number
  /// Milliseconds since the viewer last reported; 0 means no report yet.
  age_ms: number
  /// True only for a viewer that advertises painted-frame acknowledgements;
  /// the host then tracks pictures on the wire it has not seen painted.
  frame_ack?: boolean
  /// Pictures sent to this viewer and not yet acknowledged as painted.
  inflight_frames?: number
  /// How many pictures the host lets this viewer hold unpainted, derived
  /// from its measured acknowledgement interval.
  ack_window?: number
  /// Milliseconds between this viewer's acknowledgements, averaged by the
  /// host; 0 until two acks have arrived.
  ack_interval_ms?: number
  /// Milliseconds since this viewer's newest acknowledgement; absent until
  /// one arrives.
  ack_age_ms?: number
}

/// Which carrier moves this session's control and file bytes, and why it is
/// not QUIC. Mirrors the `session transport=...` line the host prints when a
/// viewer connects; absent on cores that predate it.
export interface HostStatsTransport {
  /// Short label: "quic", "ws", "http3", "quic-relay", "ws-relay", ...
  label?: string
  /// Protocol name the transport reports ("quic" / "http3" / "websocket").
  protocol?: string
  /// "direct", "relay" or a P2P path.
  path?: string
  /// "quic" when the carrier really is QUIC, "fallback" otherwise.
  carrier?: string
  /// Why QUIC was not used: peer-not-quic | quic-unavailable |
  /// relay-fallback | carrier-closed. Empty on a QUIC carrier.
  reason?: string
}

export interface HostStatsSession {
  id: number
  session: string
  authenticated: boolean
  intent: string
  channels_declared: boolean
  channels: HostStatsChannels
  /// What the viewer asked for in hello, before the host's own gates. Equal
  /// to `channels` on a legacy hello that declared nothing.
  channels_requested?: HostStatsChannels
  /// Channels the viewer asked for that the host would not carry (the remote
  /// terminal switch, intent rules). Empty when it asked for nothing.
  channels_refused?: string[]
  frames_sent: number
  /// Input events this viewer injected since it connected. 0 means the page
  /// has not sent any (it may only be watching).
  input_events: number
  /// Milliseconds since the last injected event; 0 when there has been none.
  input_age_ms: number
  /// Audio packets this session put on the wire and their wire bytes; both 0
  /// until the viewer subscribes to the loopback channel.
  audio_packets: number
  audio_bytes: number
  /// Bits per second the audio channel carried over the host's last closed
  /// rate window. Absent before one closes and on cores that do not fold it;
  /// 0 means the loopback is gated on silence right now (the channel is open
  /// but quiet), which a lifetime byte total cannot express.
  audio_kbps?: number
  /// Milliseconds from connection to the first frame the host put on the wire;
  /// 0 until that frame is sent.
  first_frame_ms: number
  /// Codec the host is encoding for this viewer right now (h264 / vp9 / vp8 /
  /// av1, or "none" until the first stream frame). Two viewers can sit on
  /// different rungs, so this is per session and not host-wide.
  stream_codec?: string
  /// Video frames this viewer received and the wire bytes they took since it
  /// connected, packet header included.
  stream_frames?: number
  stream_bytes?: number
  /// Bits per second this viewer is receiving over the host's last closed rate
  /// window. Absent until a window has closed, and on cores that do not fold
  /// one; 0 when the stream has stopped long enough to be stale.
  stream_kbps?: number
  /// Video frames this viewer's transport refused to queue; frames were lost.
  egress_drops: number
  /// Frames this viewer is losing per minute, over the host's own ten-second
  /// window. Absent until the host has two readings a second apart, and on
  /// cores that do not keep the history themselves.
  drop_rate_per_min?: number
  /// Video bytes still waiting behind the bounded writer.
  backlog_bytes: number
  /// Reliable-channel bytes (input/clipboard replies) waiting behind a full
  /// write window.
  control_backlog_bytes: number
  /// Carrier of the control/file channel for this viewer.
  transport?: HostStatsTransport
  viewer: HostStatsViewer
}

export interface HostStats {
  version: string
  totals: {
    uptime_ms: number
    sessions: number
    authenticated_sessions: number
    /** Host resident set in bytes; 0 when the platform cannot report it. */
    rss_bytes: number
    /** Peak resident set since start, in bytes; 0 when unreported. */
    rss_peak_bytes?: number
    /** Share of one core the host used over the last interval (250 = 2.5 cores). */
    cpu_percent: number
    /** False on the first poll and on any platform that cannot report CPU. */
    cpu_measured: boolean
  }
  pipeline: {
    /// False before the first frame of the measurement window.
    measured: boolean
    window_us: number
    captured: number
    encoded: number
    sent: number
    dropped: number
    bytes: number
    queue_depth: number
    capture_fps: number
    encode_fps: number
    kbps: number
    drop_ratio: number
    age_p95_us: number
    encode_p95_us: number
    /// Cost of the host's own screen read over the window. Cores before
    /// 0.12.312 omit these, and backends that do not time the read report 0;
    /// both mean "not measured", not "free".
    grabs?: number
    grab_p95_us?: number
    grab_max_us?: number
    /// Slots the host skipped before reading the screen because the server
    /// reported no change (X11 damage watch). Absent or 0 means the backend
    /// cannot answer, not that it never skips.
    grab_skips?: number
    /// Age of the newest published frame and of the last screen read (a frame
    /// or a ruled-out slot) when the host took this window. A still desktop
    /// grows the frame age while the read age stays at the sampling floor;
    /// both growing together means the capture loop stopped. 0 means "never
    /// yet", and cores before 0.12.323 omit both.
    since_frame_ms?: number
    since_read_ms?: number
    /// Verdict the host derives from the two ages above, so every surface
    /// applies the same thresholds: `live` frames are flowing, `idle` reads
    /// continue while the desktop is still, `paused` nobody watches so the
    /// capture thread sleeps, `stalled` a viewer is waiting but reads stopped,
    /// `unknown` no read yet. Cores before 0.12.324 omit it.
    state?: 'live' | 'idle' | 'paused' | 'stalled' | 'unknown'
  }
  capture?: {
    /// Whether the host runs its platform's real grabber (false on synthetic
    /// frames, with `note` saying why). Same pair `/api/state`, `/api/device`
    /// and `/healthz` carry. Cores before 0.12.385 omit them.
    available?: boolean
    backend: string
    note?: string
    running: boolean
    /// Whether the host currently expects screen reads. False means the
    /// capture thread is asleep because nobody watches, so `pipeline.state`
    /// reports `paused` and no age should be read as a stall.
    active?: boolean
    frames: number
    keyframes: number
    bytes: number
    /// Screen reads that covered the whole display / only the damaged
    /// rectangle. Cores before 0.12.317 omit them.
    full_grabs?: number
    rect_grabs?: number
    /// Slots the source ruled out before reading anything (X11 damage watch).
    /// Cumulative, so `full_grabs + rect_grabs + grab_skips` is the sampling
    /// rate the capture thread ran at since start.
    grab_skips?: number
    /// Tiles compared on the last published frame and the screen's tile
    /// count, so `6/135` says a partial read really skipped the rest.
    tile_scan?: number
    tile_total?: number
    /// How the source notices change: "xcb" (damage watch) or "timer-only"
    /// (sampling on the frame clock). Absent on backends without the split.
    damage?: string
    /// What the damage source reported on the last slot that had any: the
    /// rectangle count and the area of their union. Several rectangles whose
    /// union nearly covers the screen is why that slot read everything, since
    /// X11 answers with one cumulative box per event.
    damage_rects?: number
    damage_area?: number
  }
  /// The backend that injects input, with the same name and reach note
  /// `/healthz` prints (`services.input` / `services.input_note`). A host
  /// started with `--no-input` answers `backend: "none"`; `available: false`
  /// means the backend exists but cannot reach the desktop (no Accessibility
  /// grant, for example). Cores before 0.12.376 omit the block.
  input?: {
    backend: string
    available: boolean
    note?: string
  }
  /// Monitors the host exposes, same list a welcome carries. `count: 0` means
  /// the backend cannot enumerate displays, not that the host has one screen.
  display?: {
    count: number
    /// Index of the monitor currently captured; host-wide, every viewer moves
    /// with it.
    current: number
    width: number
    height: number
    scale: number
    items: {
      index: number
      name: string
      width: number
      height: number
      primary: boolean
      current: boolean
    }[]
  }
  /// Loopback hub state. Older cores omit this; `available: false` means the
  /// host has no audio backend, not that the channel is simply idle.
  audio?: {
    available: boolean
    /// Why the host cannot serve audio; absent on older cores.
    note?: string
    backend?: string
    quality?: string
    /// Format listeners receive after the quality downmix.
    sample_rate?: number
    channels?: number
    /// Subscribed viewers right now.
    listeners?: number
    /// Packets fanned out / suppressed by the silence gate since the previous
    /// poll, and the payload rate over that interval.
    sent_packets?: number
    muted_packets?: number
    kbps?: number
  }
  /// Access-request alerts to a Telegram chat. Older cores omit this; a core
  /// with the feature available always sends the object, with `enabled: false`
  /// when the bot token or chat id was never configured.
  telegram?: {
    enabled: boolean
    chat_id: string
    /// True once a chat is bound; `binding` is true while the one-time bind
    /// code is waiting for `/bind`. Optional: older cores omit both.
    bound?: boolean
    binding?: boolean
    access_requests: boolean
    session_events: boolean
    /// Host alerts outside a session (the startup port conflict). Optional:
    /// cores from before the subscription existed omit the field.
    alerts?: boolean
    sent?: number
    failed?: number
    abandoned?: number
    commands?: number
    approved?: number
    denied?: number
    ignored?: number
    events_sent?: number
    events_failed?: number
    events_dropped?: number
    callbacks?: number
    callbacks_stale?: number
  }
  /// Viewer -> host clipboard results as lifetime totals. The core omits the
  /// object before 0.12.341, which is not the same as a core that has never
  /// received a copy (that reports zeros). `applied` counts copies written to
  /// this machine's clipboard, `applied_rich` the subset that also published
  /// `text/html`, and the two `html_dropped_*` totals count fragments that
  /// arrived while the plain text landed without the formatting.
  ///
  /// `announced*` is the other direction (a copy made here, offered to the
  /// viewers) and arrived in 0.12.343; a core older than that omits those three
  /// fields while still reporting the block, so the panel has to tell "no copy
  /// was sent" (0) from "this core cannot say" (absent).
  ///
  /// `images_*` counts pictures, which travel as one virtual file over the pull
  /// channel: `images_announced` copies offered, `images_with_text` those that
  /// carried the same copy's text, `images_unrouted` those no viewer pulled
  /// (nobody connected, channel off, or every candidate lacked the pull path),
  /// and `images_dropped_too_large` those over the size cap, which never left.
  clipboard?: {
    available: boolean
    backend: string
    rich_text: boolean
    disabled: boolean
    applied: number
    applied_rich: number
    html_dropped_too_large: number
    html_dropped_no_rich_text: number
    announced?: number
    announced_rich?: number
    announced_unrouted?: number
    images_announced?: number
    images_with_text?: number
    images_unrouted?: number
    images_dropped_too_large?: number
    note?: string
  }
  sessions: HostStatsSession[]
}

/// Loopback-only read of the host's capture and session statistics. Older
/// cores answer 404; callers should treat that as "no panel" rather than an
/// error.
export function fetchHostStats(token: string): Promise<HostStats> {
  return request<HostStats>('/api/stats', {}, token)
}

/// Bind state of the Telegram alert chat. The core only answers this on the
/// host machine itself (loopback peer and Host), because `code` is what turns a
/// private chat into the destination for access requests.
export interface TelegramBind {
  enabled: boolean
  bound: boolean
  chat_id: string
  code: string
  access_requests?: boolean
  session_events?: boolean
  alerts?: boolean
}

export function fetchTelegramBind(token: string): Promise<TelegramBind> {
  return request<TelegramBind>('/api/telegram/bind', {}, token)
}

/// Disconnect one live viewer from the host's own page. Loopback only on the
/// core side: a remote viewer gets 403 loopback_only.
export function postKickSession(
  token: string,
  id: number,
): Promise<{ ok: boolean; id: number }> {
  return request<{ ok: boolean; id: number }>(
    `/api/sessions/kick?id=${id}`,
    { method: 'POST' },
    token,
  )
}

export function postAccessDecision(
  token: string,
  id: number,
  allow: boolean,
): Promise<{ ok: boolean }> {
  return request<{ ok: boolean }>(
    `/api/access/${allow ? 'approve' : 'deny'}?id=${id}`,
    { method: 'POST' },
    token,
  )
}

export function postAuthCode(
  token: string,
  mode: 'single' | 'multi',
  uses: number,
  value: string,
): Promise<AuthCode> {
  const query = new URLSearchParams({ mode, uses: String(uses), value })
  return request<AuthCode>(
    `/api/auth/code?${query.toString()}`,
    { method: 'POST' },
    token,
  )
}

export function postCodePolicy(
  token: string,
  single: boolean,
  multi: boolean,
): Promise<AuthCode> {
  const query = new URLSearchParams({
    single: single ? '1' : '0',
    multi: multi ? '1' : '0',
  })
  return request<AuthCode>(
    `/api/auth/code-policy?${query.toString()}`,
    { method: 'POST' },
    token,
  )
}

export async function postLongTermCode(
  token: string,
  value: string,
): Promise<string> {
  const query = new URLSearchParams({ value })
  const result = await request<{ long_term_code: string }>(
    `/api/auth/long-term?${query.toString()}`,
    { method: 'POST' },
    token,
  )
  return result.long_term_code
}

export async function postLockTimeout(
  token: string,
  seconds: number,
): Promise<number> {
  const result = await request<{ lock_timeout: number }>(
    `/api/lock-timeout?seconds=${seconds}`,
    { method: 'POST' },
    token,
  )
  return result.lock_timeout
}

export interface ChatEntry {
  id: number
  from: 'remote' | 'host' | string
  sender_name?: string
  sender_id?: string
  sender_session?: number
  text: string
  ts: number
}

export interface ChatResult {
  messages: ChatEntry[]
  cursor: number
}

/// Host-side chat log. Loopback only; the session websocket carries the other
/// direction for a controlling client.
export function fetchChat(token: string, since: number): Promise<ChatResult> {
  return request<ChatResult>(`/api/chat?since=${since}`, {}, token)
}

export function postChat(token: string, text: string): Promise<void> {
  const query = new URLSearchParams({ text })
  return request<void>(`/api/chat?${query.toString()}`, { method: 'POST' }, token)
}

export interface ClipboardFileInfo {
  id: string
  name: string
  size: number
  /// The local core staged this file from the remote: do not offer it back.
  echo?: boolean
}

export interface ClipboardFilesResult {
  version: number
  files: ClipboardFileInfo[]
}

/// The PNG currently on the *local* core's clipboard (loopback only).
/// `size` is zero when the clipboard holds no image. `echo` is true for an
/// image this core just wrote while applying a remote clipboard.
export interface ClipboardImageInfo {
  version: number
  size: number
  hash?: string
  echo?: boolean
  too_large?: boolean
}

export function fetchClipboardImageInfo(
  token: string,
): Promise<ClipboardImageInfo> {
  return request<ClipboardImageInfo>('/api/clipboard-image-info', {}, token)
}

/// The PNG bytes of the local clipboard image.
export async function fetchClipboardImage(
  token: string,
): Promise<ArrayBuffer> {
  const headers = new Headers()
  if (token) headers.set('Authorization', `Bearer ${token}`)
  if (clientToken) headers.set('X-MoLink-Client', clientToken)
  const response = await fetch(`${coreBaseUrl()}/api/clipboard-image`, {
    headers,
    cache: 'no-store',
  })
  if (!response.ok) {
    let code = ''
    try {
      const body = (await response.json()) as { code?: string }
      code = body.code ?? ''
    } catch {
      // Ignore malformed error bodies.
    }
    throw new ApiError(response.status, code || 'clipboard_image_failed')
  }
  return response.arrayBuffer()
}

/// Put a downloaded PNG on the local clipboard. `text` is the text copied
/// with the same image, if any: both formats are written in one operation so
/// the later one does not clear the earlier one.
export function applyClipboardImage(
  token: string,
  id: string,
  text?: string,
): Promise<{ ok: boolean; count: number }> {
  return request<{ ok: boolean; count: number }>(
    '/api/clipboard-image-apply',
    {
      method: 'POST',
      headers: { 'Content-Type': 'application/json' },
      body: JSON.stringify(text ? { ids: [id], text } : { ids: [id] }),
    },
    token,
  )
}

/// Files currently on the *local* core's clipboard (loopback only).
export function fetchClipboardFiles(
  token: string,
): Promise<ClipboardFilesResult> {
  return request<ClipboardFilesResult>('/api/clipboard-files', {}, token)
}

/// Contents of one file on the local clipboard. The id is opaque; the core
/// refuses ids that are no longer in the clipboard.
///
/// With `offset`/`length` only that range is returned, which is how the host's
/// virtual-file `fetch` is answered without reading (or uploading) the whole
/// file.
export async function fetchClipboardFile(
  token: string,
  id: string,
  offset?: number,
  length?: number,
): Promise<ArrayBuffer> {
  const headers = new Headers()
  if (token) headers.set('Authorization', `Bearer ${token}`)
  if (clientToken) headers.set('X-MoLink-Client', clientToken)
  const response = await fetch(
    `${coreBaseUrl()}/api/clipboard-file?id=${encodeURIComponent(id)}` +
      clipboardRangeQuery(offset, length),
    { headers, cache: 'no-store' },
  )
  if (!response.ok) {
    let code = ''
    try {
      const body = (await response.json()) as { code?: string }
      code = body.code ?? ''
    } catch {
      // Ignore malformed error bodies.
    }
    throw new ApiError(response.status, code || 'clipboard_file_failed')
  }
  return response.arrayBuffer()
}

/// One staged remote file. `path` is the final path it will have once applied;
/// the bytes live in a private temp file until then.
export interface StagedClipboardFile {
  id: string
  path: string
}

/// Declare a file that is about to be downloaded into the local staging area.
/// Loopback only: the core refuses a remote page.
export function stageClipboardFile(
  token: string,
  name: string,
  size: number,
  batch?: string,
  /// Path inside the copied folder tree, when the host sent one: the staged
  /// entry then keeps the directory structure instead of flattening it.
  rel?: string,
  isDir?: boolean,
): Promise<StagedClipboardFile> {
  const body: Record<string, unknown> = { name, size }
  if (batch) body.batch = batch
  if (rel) body.rel = rel
  if (isDir) body.is_dir = true
  return request<StagedClipboardFile>(
    '/api/clipboard-stage',
    {
      method: 'POST',
      headers: { 'Content-Type': 'application/json' },
      body: JSON.stringify(body),
    },
    token,
  )
}

/// Append one contiguous chunk. The core answers 409 when `offset` is not the
/// number of bytes already received and 413 when the chunk crosses the
/// declared size.
export function appendClipboardStage(
  token: string,
  id: string,
  offset: number,
  data: Uint8Array,
): Promise<void> {
  return request<void>(
    `/api/clipboard-stage/${encodeURIComponent(id)}?offset=${offset}`,
    {
      method: 'POST',
      headers: { 'Content-Type': 'application/octet-stream' },
      // Copy into an ArrayBuffer so fetch does not see a possibly shared
      // backing store (Fetch BodyInit rejects SharedArrayBuffer views).
      body: new Uint8Array(data).buffer,
    },
    token,
  )
}

/// Delete an unfinished staging entry (clipboard changed mid-download).
export function abortClipboardStage(
  token: string,
  id: string,
): Promise<{ ok: boolean }> {
  return request<{ ok: boolean }>(
    `/api/clipboard-stage/${encodeURIComponent(id)}`,
    { method: 'DELETE' },
    token,
  )
}

/// After every file is complete, hand the ordered ids to the local clipboard.
export function applyClipboardStage(
  token: string,
  ids: string[],
): Promise<{ ok: boolean; count: number }> {
  return request<{ ok: boolean; count: number }>(
    '/api/clipboard-apply',
    {
      method: 'POST',
      headers: { 'Content-Type': 'application/json' },
      body: JSON.stringify({ ids }),
    },
    token,
  )
}

export interface VirtualClipboardOfferFile {
  id: number
  name: string
  size: number
}

export interface VirtualClipboardOffer {
  ok: boolean
  mount: string
  omitted: number
  paths: string[]
}

/// Publish remote clipboard files on this machine's clipboard and return the
/// relay generation. Linux mounts them read-only (FUSE); Windows installs an
/// OLE virtual-file data object so Explorer runs the copy itself. Loopback
/// only. The reply's `mount` id is used to open the relay WebSocket; a failed
/// offer throws ApiError (`clipboard_virtual_unavailable`,
/// `clipboard_virtual_mount_failed`, …) so the caller can fall back to
/// downloading.
export function offerVirtualClipboard(
  token: string,
  files: VirtualClipboardOfferFile[],
  session: string,
): Promise<VirtualClipboardOffer> {
  return request<VirtualClipboardOffer>(
    '/api/clipboard-virtual-offer',
    {
      method: 'POST',
      headers: { 'Content-Type': 'application/json' },
      body: JSON.stringify({ files, session }),
    },
    token,
  )
}

/// Unmount a generation. Without `mount` the core clears whatever it owns;
/// with it, a stale tab cannot unmount a newer copy.
export function clearVirtualClipboard(
  token: string,
  mount?: string,
): Promise<{ ok: boolean; cleared: boolean }> {
  return request<{ ok: boolean; cleared: boolean }>(
    '/api/clipboard-virtual-clear',
    {
      method: 'POST',
      headers: { 'Content-Type': 'application/json' },
      body: JSON.stringify(mount ? { mount } : {}),
    },
    token,
  )
}

/// Loopback WebSocket that relays virtual-file pulls. It lives outside
/// `/api/`, so the browser's (header-less) upgrade is not sent through the
/// bearer-token guard; the core checks the peer is loopback instead.
export function virtualClipboardBridgeUrl(mount: string): string {
  const base = coreBaseUrl().replace(/^http/, 'ws')
  return `${base}/ws/clipboard-virtual?mount=${encodeURIComponent(mount)}`
}

export interface CallState {
  state: 'idle' | 'ringing' | 'active'
  started_ms: number
  host_microphone: boolean
}

export function fetchCall(token: string): Promise<CallState> {
  return request<CallState>('/api/call', {}, token)
}

export function postCall(
  token: string,
  action: 'accept' | 'decline' | 'end',
): Promise<void> {
  return request<void>(
    `/api/call?action=${action}`,
    { method: 'POST' },
    token,
  )
}


export function fetchServerConfig(token: string): Promise<ServerConfig> {
  return request<ServerConfig>('/api/server', {}, token)
}

export function postServerConfig(
  token: string,
  url: string,
  invite: string,
  ca: string,
): Promise<ServerConfig> {
  const query = new URLSearchParams({ url, invite, ca })
  return request<ServerConfig>(
    `/api/server?${query.toString()}`,
    { method: 'POST' },
    token,
  )
}

/// Toggle the remote directory without touching a configured custom URL.
export function postServerEnabled(
  token: string,
  enabled: boolean,
): Promise<ServerConfig> {
  return request<ServerConfig>(
    `/api/server?enabled=${enabled ? 1 : 0}`,
    { method: 'POST' },
    token,
  )
}

export function saveAvatar(token: string, avatar: string): Promise<{ avatar: string }> {
  return request<{ avatar: string }>(
    '/api/avatar',
    {
      method: 'POST',
      headers: { 'Content-Type': 'application/json' },
      body: JSON.stringify({ avatar }),
    },
    token,
  )
}

export interface FsEntry {
  name: string
  dir: boolean
  size: number
  mtime?: number
  hidden?: boolean
  /// Symlink or Windows junction/reparse point.
  link?: boolean
  /// Present on volume-list rows only: the absolute root to open.
  path?: string
  /// "fixed", "removable", "network", "cdrom", "ram", "home", "unknown".
  kind?: string
  /// Set when the name was readable but its metadata was not.
  error?: string
  root?: boolean
}

export interface FsRoot {
  name: string
  path: string
  kind: string
}

/// A folder listing from the *local* core (`/api/fs/list`). It exists so the
/// desktop client can navigate a path typed by hand, which the browser's File
/// System Access API cannot do. Only valid when `/api/state` reported
/// `local: true`; a remote page must never call it.
export interface FsListing {
  path: string
  root: string
  parent: string
  roots: FsRoot[]
  entries: FsEntry[]
}

export function fetchLocalDirectory(
  token: string,
  path: string,
): Promise<FsListing> {
  const query = new URLSearchParams({ path })
  return request<FsListing>(`/api/fs/list?${query.toString()}`, {}, token)
}

/// `request` with the same auth headers, for endpoints that return bytes or
/// accept a binary body instead of JSON.
function binaryRequest(
  path: string,
  init: RequestInit,
  token: string,
): Promise<Response> {
  const headers = new Headers(init.headers)
  if (token) headers.set('Authorization', `Bearer ${token}`)
  if (clientToken) headers.set('X-MoLink-Client', clientToken)
  return fetch(`${coreBaseUrl()}${path}`, {
    ...init,
    headers,
    cache: 'no-store',
  })
}

/// One range of a local file, read by the local core (desktop shell only).
export async function readLocalFileRange(
  token: string,
  path: string,
  offset: number,
  length: number,
): Promise<Uint8Array> {
  const query = new URLSearchParams({
    path,
    offset: String(offset),
    length: String(length),
  })
  const response = await binaryRequest(
    `/api/fs/read?${query.toString()}`,
    {},
    token,
  )
  if (!response.ok) throw new ApiError(response.status, 'read_failed')
  return new Uint8Array(await response.arrayBuffer())
}

/// Appends one received chunk to a local staging file. `truncate` is set for
/// the first chunk so a retried transfer starts from a clean file.
export async function writeLocalFileChunk(
  token: string,
  path: string,
  offset: number,
  data: Uint8Array,
  truncate: boolean,
): Promise<void> {
  const query = new URLSearchParams({
    path,
    offset: String(offset),
    truncate: truncate ? '1' : '0',
  })
  const response = await binaryRequest(
    `/api/fs/write?${query.toString()}`,
    { method: 'POST', body: data as BodyInit },
    token,
  )
  if (!response.ok) throw new ApiError(response.status, 'write_failed')
}

/// Renames a finished staging file into place. The server picks a non-existing
/// name (`name (1).ext`) rather than overwriting another file.
export async function moveLocalFile(
  token: string,
  from: string,
  to: string,
): Promise<string> {
  const result = await request<{ ok: boolean; path?: string; message?: string }>(
    '/api/fs/move',
    {
      method: 'POST',
      headers: { 'Content-Type': 'application/json' },
      body: JSON.stringify({ from, to }),
    },
    token,
  )
  if (!result.ok || !result.path) {
    throw new ApiError(500, 'move_failed')
  }
  return result.path
}

/// Creates a folder (and parents) on this machine for a received tree.
export async function makeLocalDirectory(
  token: string,
  path: string,
): Promise<void> {
  const result = await request<{ ok: boolean }>(
    '/api/fs/mkdir',
    {
      method: 'POST',
      headers: { 'Content-Type': 'application/json' },
      body: JSON.stringify({ path }),
    },
    token,
  )
  if (!result.ok) throw new ApiError(500, 'mkdir_failed')
}

/// Removes a staging file after a cancelled/failed download.
export async function removeLocalFile(
  token: string,
  path: string,
): Promise<void> {
  await request<{ ok: boolean }>(
    '/api/fs/remove',
    {
      method: 'POST',
      headers: { 'Content-Type': 'application/json' },
      body: JSON.stringify({ path }),
    },
    token,
  )
}

/// Ask the directory to join a shared code, or to issue a fresh one for this
/// device (which revokes the code it owned).
export function postDomain(
  token: string,
  action: 'join' | 'rotate',
  code?: string,
): Promise<DomainConfig> {
  return request<DomainConfig>(
    '/api/domain',
    {
      method: 'POST',
      headers: { 'Content-Type': 'application/json' },
      body: JSON.stringify({ action, code }),
    },
    token,
  )
}

export function fetchDomainDevices(token: string): Promise<DomainList> {
  return request<DomainList>('/api/domain/devices', {}, token)
}

export function fetchUiPreferences(token: string): Promise<UiPreferences> {
  return request<UiPreferences>('/api/ui-preferences', {}, token)
}

export function saveUiPreferences(
  token: string,
  value: UiPreferences,
): Promise<UiPreferences> {
  return request<UiPreferences>(
    '/api/ui-preferences',
    {
      method: 'POST',
      headers: { 'Content-Type': 'application/json' },
      body: JSON.stringify(value),
    },
    token,
  )
}

/// Batch online status for the saved/recent device list. The directory only
/// returns the caller's own list of IDs; there is no global enumeration.
///
/// Lookups go through the local core: the directory's certificate may be a
/// private/Origin CA that the browser does not trust, while the core carries
/// (or is configured with) that CA.
export async function lookupDevices(
  serverUrl: string,
  token: string,
  ids: string[],
): Promise<PeerStatus[]> {
  if (!serverUrl || ids.length === 0) return []
  const query = ids.slice(0, 20).map(encodeURIComponent).join(',')
  const body = await request<{ devices?: PeerStatus[] }>(
    `/api/directory/devices?ids=${query}`,
    {},
    token,
  )
  return body.devices ?? []
}

/// Resolves a device ID via the local core's directory connection.
export async function lookupDevice(
  serverUrl: string,
  token: string,
  id: string,
): Promise<DeviceLookup> {
  if (!serverUrl) throw new ApiError(0, 'server_not_configured')
  return request<DeviceLookup>(
    `/api/directory/device?id=${encodeURIComponent(id)}`,
    {},
    token,
  )
}

export interface PortmapList {
  code: string
  mappings: PortMapping[]
}

export interface PortmapUpdate {
  code: string
  mapping: PortMapping
  listen_port?: number
}

export function fetchPortMappings(token: string): Promise<PortmapList> {
  return request<PortmapList>('/api/portmap', {}, token)
}

export function fetchPortmapPresets(
  token: string,
): Promise<{ code: string; presets: PortmapPreset[] }> {
  return request<{ code: string; presets: PortmapPreset[] }>(
    '/api/portmap/presets',
    {},
    token,
  )
}

export function createPortMapping(
  token: string,
  input: PortmapCreateInput,
): Promise<PortmapUpdate> {
  return request<PortmapUpdate>(
    '/api/portmap',
    {
      method: 'POST',
      headers: { 'Content-Type': 'application/json' },
      body: JSON.stringify(input),
    },
    token,
  )
}

export interface PortmapPatch {
  enabled?: boolean
  target_host?: string
  target_port?: number
}

export function patchPortMapping(
  token: string,
  id: number,
  patch: PortmapPatch,
): Promise<PortmapUpdate> {
  return request<PortmapUpdate>(
    `/api/portmap/${id}`,
    {
      method: 'PATCH',
      headers: { 'Content-Type': 'application/json' },
      body: JSON.stringify(patch),
    },
    token,
  )
}

export function deletePortMapping(
  token: string,
  id: number,
): Promise<{ code: string }> {
  return request<{ code: string }>(
    `/api/portmap/${id}`,
    { method: 'DELETE' },
    token,
  )
}

// ---- self-update ---------------------------------------------------------

export type UpdatePhase =
  | 'idle'
  | 'checking'
  | 'downloading'
  | 'verifying'
  | 'installing'
  | 'needs_restart'
  | 'needs_privilege'
  | 'done'
  | 'error'

export interface UpdateAssetInfo {
  name: string
  url: string
  size: number
  /// `sha256:<hex>` when the release published a digest; empty otherwise.
  sha256: string
}

export interface UpdateState {
  phase: UpdatePhase
  current: string
  latest: string
  update_available: boolean
  asset_index: number
  asset: UpdateAssetInfo | null
  bytes: number
  total_bytes: number
  /// 0..1; stays 0 when the total is unknown.
  progress: number
  form: string
  error_code: string
  message: string
  exit_code: number
}

/// Starts a background release check on the core and returns the initial
/// state; poll fetchUpdateState() until the phase leaves `checking`.
export function checkCoreUpdate(token: string): Promise<UpdateState> {
  return request<UpdateState>('/api/update/check', {}, token)
}

/// Starts downloading, verifying and installing. The response is immediate;
/// progress comes from fetchUpdateState().
export function applyCoreUpdate(
  token: string,
  assetIndex = -1,
  restart = true,
): Promise<UpdateState> {
  return request<UpdateState>(
    '/api/update/apply',
    {
      method: 'POST',
      headers: { 'Content-Type': 'application/json' },
      body: JSON.stringify({ asset: assetIndex, restart }),
    },
    token,
  )
}

export function fetchUpdateState(token: string): Promise<UpdateState> {
  return request<UpdateState>('/api/update/state', {}, token)
}
