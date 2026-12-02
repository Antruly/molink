/// The query-string half of `POST /api/settings`. Kept pure so `node --test`
/// can cover which parameters are sent without a core or a browser.
///
/// Two rules matter here:
/// * `allow_remote`, `allow_web`, `discovery`, `access_requests` and `name`
///   are always sent; the core falls back to the stored value for anything
///   absent.
/// * Every other field is only sent when the caller changed it, so a save
///   from one panel never overwrites a setting it does not own.
export interface SettingsSaveValues {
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
  /// Remote terminal opt-in. Only sent when the switch was touched.
  terminalEnabled?: boolean
  /// Paint the host pointer into the stream. Only sent when touched.
  showRemoteCursor?: boolean
  /// Skip the directory's certificate check. Off by default; only sent when
  /// the switch was touched.
  serverInsecureTls?: boolean
}

export function settingsSaveQuery(values: SettingsSaveValues): URLSearchParams {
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
    query.set('port_forward_enabled', values.portForwardEnabled ? '1' : '0')
  }
  if (values.terminalEnabled !== undefined) {
    query.set('terminal_enabled', values.terminalEnabled ? '1' : '0')
  }
  if (values.showRemoteCursor !== undefined) {
    query.set('show_remote_cursor', values.showRemoteCursor ? '1' : '0')
  }
  if (values.serverInsecureTls !== undefined) {
    query.set('server_insecure_tls', values.serverInsecureTls ? '1' : '0')
  }
  return query
}
