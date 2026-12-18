import {
  ArrowLeftRight,
  Copy,
  Eye,
  EyeOff,
  Info,
  Monitor,
  Network,
  RefreshCw,
  ScrollText,
  Send,
  Server,
  Settings2,
  ShieldCheck,
  X,
} from 'lucide-react'
import { useCallback, useEffect, useRef, useState } from 'react'
import { useTranslation } from 'react-i18next'
import {
  disableTwoFactor,
  enableTwoFactor,
  fetchServerConfig,
  fetchTelegramBind,
  fetchTwoFactor,
  postServerConfig,
  publicDeviceId,
  restartRequiredKeys,
  type AuthCode,
  type SecuritySettings,
  type ServerConfig,
  type TelegramBind,
} from '../lib/api'
import { useAppStore } from '../store/app'
import { settingsFailureNoteKey } from '../lib/settings-failure'
import { telegramNavStatus } from '../lib/telegram-status'
import {
  AUDIO_QUALITY_OPTIONS,
  currentAudioQuality,
  type AudioQuality,
} from '../lib/audio-quality'
import { AboutPanel } from './AboutPanel'
import { DiagLogPanel } from './DiagLogPanel'
import { PortMapPanel } from './PortMapPanel'
import { PreferencesControls } from './PreferencesControls'
import { TelegramPanel } from './TelegramPanel'

function Switch({
  checked,
  disabled,
  onChange,
  label,
}: {
  checked: boolean
  disabled?: boolean
  onChange: (checked: boolean) => void
  label: string
}) {
  return (
    <button
      type="button"
      role="switch"
      aria-checked={checked}
      aria-label={label}
      disabled={disabled}
      onClick={() => onChange(!checked)}
      className={
        'relative h-6 w-11 shrink-0 rounded-full border transition ' +
        (checked ? 'border-accent/50 bg-accent/80' : 'border-line bg-panel') +
        (disabled ? ' opacity-40' : '')
      }
    >
      <span
        className={
          'absolute top-0.5 rounded-full bg-surface shadow transition-all ' +
          (checked ? 'left-[22px]' : 'left-0.5')
        }
        style={{ width: '1.125rem', height: '1.125rem' }}
      />
    </button>
  )
}

function SecurityControls({
  settings,
  onSave,
  onLongTerm,
  onCustomCode,
  code,
  onCodePolicy,
  local,
}: {
  settings: SecuritySettings
  onSave: (values: {
    allowRemote: boolean
    allowWeb: boolean
    discovery: boolean
    allowAccessRequests: boolean
    /// Fan a host clipboard change out to every viewer when no viewer is the
    /// active one; off by default.
    syncBetweenSessions?: boolean
    encryptRemote: boolean
    encryptLan: boolean
    /// Skip the directory's certificate check; off by default.
    serverInsecureTls: boolean
    name: string
    stunServer?: string
    ipAllowlist?: string
    audioQuality?: AudioQuality
    terminalEnabled?: boolean
  }) => Promise<boolean>
  onLongTerm: (value: string) => Promise<boolean>
  onCustomCode: (uses: number, value: string) => Promise<AuthCode | null>
  code: AuthCode | null
  onCodePolicy: (single: boolean, multi: boolean) => Promise<AuthCode | null>
  /// Verification codes (long-term, single/multi, policy) stay loopback-only;
  /// a remote session sees the current values but not the edit controls.
  local: boolean
}) {
  const { t } = useTranslation()
  const [allowRemote, setAllowRemote] = useState(settings.allow_remote_access)
  const [allowWeb, setAllowWeb] = useState(settings.allow_web_client)
  const [discovery, setDiscovery] = useState(settings.discovery_enabled)
  const [allowAccessRequests, setAllowAccessRequests] = useState(
    settings.allow_access_requests,
  )
  const [syncBetweenSessions, setSyncBetweenSessions] = useState(
    settings.allow_sync_between_sessions === true,
  )
  const [terminalEnabled, setTerminalEnabled] = useState(
    settings.terminal_enabled === true,
  )
  const [encryptRemote, setEncryptRemote] = useState(
    settings.encrypt_remote !== false,
  )
  const [encryptLan, setEncryptLan] = useState(
    settings.encrypt_lan === true,
  )
  const [serverInsecureTls, setServerInsecureTls] = useState(
    settings.server_insecure_tls === true,
  )
  const [name, setName] = useState(settings.device_name)
  const [stunServer, setStunServer] = useState(settings.stun_server ?? '')
  const [ipAllowlist, setIpAllowlist] = useState(settings.ip_allowlist ?? '')
  const [audioQuality, setAudioQuality] = useState<AudioQuality>(
    currentAudioQuality(settings),
  )
  /// Set while the user is editing the field after a refused save, so the
  /// stale "entry N is not a valid CIDR" note does not follow their typing.
  const [allowlistDirty, setAllowlistDirty] = useState(false)
  /// The store keeps the reason a save was refused; only the allowlist is a
  /// free-text list where "save failed" is not enough to fix the input.
  const settingsFailure = useAppStore((state) => state.settingsFailure)
  const allowlistRefused =
    !allowlistDirty && settingsFailureNoteKey(settingsFailure) !== null
  const allowlistEntry = settingsFailure?.entry ?? 0
  const [longTerm, setLongTerm] = useState('')
  const [showLongTerm, setShowLongTerm] = useState(false)
  const [customUses, setCustomUses] = useState('1')
  const [singleEnabled, setSingleEnabled] = useState(
    code?.single_enabled !== false,
  )
  const [multiEnabled, setMultiEnabled] = useState(
    code?.multi_enabled !== false,
  )
  const applyPolicy = async (single: boolean, multi: boolean) => {
    const result = await onCodePolicy(single, multi)
    if (result) {
      setSingleEnabled(result.single_enabled !== false)
      setMultiEnabled(result.multi_enabled !== false)
      setNote(t('settings.saved'))
    } else {
      setNote(t('error.settings_failed'))
    }
  }
  const [customValue, setCustomValue] = useState('')
  const [note, setNote] = useState<string | null>(null)
  const restartKeys = new Set(restartRequiredKeys(settings))
  const restartBadge = (key: string) =>
    restartKeys.has(key) ? (
      <span
        className="ml-1 inline-flex items-center rounded border border-warn/40 bg-warn/10 px-1 py-0.5 align-middle text-[9px] leading-none text-warn"
        data-restart-required={key}
      >
        {t('settings.restartRequired')}
      </span>
    ) : null

  const persist = async (values: {
    allowRemote?: boolean
    allowWeb?: boolean
    discovery?: boolean
    allowAccessRequests?: boolean
    syncBetweenSessions?: boolean
    encryptRemote?: boolean
    encryptLan?: boolean
    serverInsecureTls?: boolean
    name?: string
    stunServer?: string
    ipAllowlist?: string
    audioQuality?: AudioQuality
    terminalEnabled?: boolean
  }) => {
    const nextRemote = values.allowRemote ?? allowRemote
    const ok = await onSave({
      allowRemote: nextRemote,
      allowWeb: values.allowWeb ?? allowWeb,
      discovery: nextRemote ? (values.discovery ?? discovery) : false,
      allowAccessRequests:
        values.allowAccessRequests ?? allowAccessRequests,
      syncBetweenSessions:
        values.syncBetweenSessions ?? syncBetweenSessions,
      encryptRemote: values.encryptRemote ?? encryptRemote,
      encryptLan: values.encryptLan ?? encryptLan,
      serverInsecureTls: values.serverInsecureTls ?? serverInsecureTls,
      name: values.name ?? settings.device_name,
      stunServer: values.stunServer ?? stunServer,
      ipAllowlist: values.ipAllowlist ?? ipAllowlist,
      audioQuality: values.audioQuality,
      terminalEnabled: values.terminalEnabled ?? terminalEnabled,
    })
    setNote(ok ? t('settings.saved') : t('error.settings_failed'))
    return ok
  }

  const applyLongTerm = async (value: string) => {
    const ok = await onLongTerm(value)
    setNote(ok ? t('settings.saved') : t('error.settings_failed'))
    if (ok) setLongTerm('')
  }

  const applyCustomCode = async () => {
    const uses = Number(customUses)
    if (!Number.isInteger(uses) || uses < 1) {
      setNote(t('error.invalid_uses'))
      return
    }
    const code = await onCustomCode(uses, customValue.trim())
    setNote(code ? t('settings.saved') : t('error.settings_failed'))
    if (code) setCustomValue('')
  }

  return (
    <div className="space-y-4">
      <div className="flex items-center gap-2 text-[12px] font-medium text-ink">
        <ShieldCheck size={14} className="text-accent" />
        {t('settings.security')}
      </div>

      <div className="space-y-3 rounded-lg border border-line bg-panel/60 p-3">
        <div className="flex items-start justify-between gap-3">
          <div>
            <div className="text-[12px] text-ink">{t('settings.allowRemote')}</div>
            <div className="mt-0.5 text-[11px] text-muted">
              {t('settings.allowRemoteHint')}
            </div>
          </div>
          <Switch
            checked={allowRemote}
            onChange={(value) => {
              setAllowRemote(value)
              if (!value) setDiscovery(false)
              void persist({
                allowRemote: value,
                discovery: value ? discovery : false,
              })
            }}
            label={t('settings.allowRemote')}
          />
        </div>
        <div className="flex items-start justify-between gap-3">
          <div>
            <div className="text-[12px] text-ink">{t('settings.allowWeb')}</div>
            <div className="mt-0.5 text-[11px] text-muted">
              {t('settings.allowWebHint')}
            </div>
          </div>
          <Switch
            checked={allowWeb}
            onChange={(value) => {
              setAllowWeb(value)
              void persist({ allowWeb: value })
            }}
            label={t('settings.allowWeb')}
          />
        </div>
        <div className="flex items-start justify-between gap-3">
          <div>
            <div className="text-[12px] text-ink">{t('settings.discovery')}</div>
            <div className="mt-0.5 text-[11px] text-muted">
              {t('settings.discoveryHint')}
            </div>
          </div>
          <Switch
            checked={discovery}
            disabled={!allowRemote}
            onChange={(value) => {
              setDiscovery(value)
              void persist({ discovery: value })
            }}
            label={t('settings.discovery')}
          />
        </div>
        <div className="flex items-start justify-between gap-3">
          <div>
            <div className="text-[12px] text-ink">
              {t('settings.allowAccessRequests')}
            </div>
            <div className="mt-0.5 text-[11px] text-muted">
              {t('settings.allowAccessRequestsHint')}
            </div>
          </div>
          <Switch
            checked={allowAccessRequests}
            onChange={(value) => {
              setAllowAccessRequests(value)
              void persist({ allowAccessRequests: value })
            }}
            label={t('settings.allowAccessRequests')}
          />
        </div>
        <div className="flex items-start justify-between gap-3">
          <div>
            <div className="text-[12px] text-ink">
              {t('settings.allowTerminal')}
            </div>
            <div className="mt-0.5 text-[11px] text-muted">
              {t('settings.allowTerminalHint')}
            </div>
          </div>
          <Switch
            checked={terminalEnabled}
            onChange={(value) => {
              setTerminalEnabled(value)
              void persist({ terminalEnabled: value })
            }}
            label={t('settings.allowTerminal')}
          />
        </div>
        <div className="flex items-start justify-between gap-3">
          <div>
            <div className="text-[12px] text-ink">
              {t('settings.syncBetweenSessions')}
            </div>
            <div className="mt-0.5 text-[11px] text-muted">
              {t('settings.syncBetweenSessionsHint')}
            </div>
          </div>
          <Switch
            checked={syncBetweenSessions}
            onChange={(value) => {
              setSyncBetweenSessions(value)
              void persist({ syncBetweenSessions: value })
            }}
            label={t('settings.syncBetweenSessions')}
          />
        </div>
        <div className="flex items-start justify-between gap-3">
          <div>
            <div className="text-[12px] text-ink">
              {t('settings.encryptRemote')}
              {restartBadge('encrypt_remote')}
            </div>
            <div className="mt-0.5 text-[11px] text-muted">
              {t('settings.encryptRemoteHint')}
            </div>
          </div>
          <Switch
            checked={encryptRemote}
            onChange={(value) => {
              setEncryptRemote(value)
              void persist({ encryptRemote: value })
            }}
            label={t('settings.encryptRemote')}
          />
        </div>
        <div className="flex items-start justify-between gap-3">
          <div>
            <div className="text-[12px] text-ink">
              {t('settings.encryptLan')}
              {restartBadge('encrypt_lan')}
            </div>
            <div className="mt-0.5 text-[11px] text-muted">
              {t('settings.encryptLanHint')}
            </div>
          </div>
          <Switch
            checked={encryptLan}
            onChange={(value) => {
              setEncryptLan(value)
              void persist({ encryptLan: value })
            }}
            label={t('settings.encryptLan')}
          />
        </div>
        <div className="flex items-start justify-between gap-3">
          <div>
            <div className="text-[12px] text-ink">
              {t('settings.serverInsecureTls')}
            </div>
            <div className="mt-0.5 text-[11px] text-muted">
              {t('settings.serverInsecureTlsHint')}
            </div>
            {serverInsecureTls ? (
              <div className="mt-1 text-[10px] leading-relaxed text-warn">
                {t('settings.serverInsecureTlsWarning')}
              </div>
            ) : null}
          </div>
          <Switch
            checked={serverInsecureTls}
            onChange={(value) => {
              setServerInsecureTls(value)
              void persist({ serverInsecureTls: value })
            }}
            label={t('settings.serverInsecureTls')}
          />
        </div>
        <label className="block">
          <span className="mb-1 block text-[10px] uppercase tracking-[0.14em] text-muted">
            {t('settings.ipAllowlist')}
          </span>
          <textarea
            className="field min-h-[72px] w-full px-2 py-1 font-mono text-[11px]"
            value={ipAllowlist}
            onChange={(event) => {
              setIpAllowlist(event.target.value)
              setAllowlistDirty(true)
            }}
            onBlur={() => {
              setAllowlistDirty(false)
              void persist({ ipAllowlist })
            }}
            placeholder={'192.168.2.0/24 10.0.0.5/32 fd00::/8'}
            spellCheck={false}
          />
          <span className="mt-1 block text-[10px] leading-relaxed text-muted">
            {t('settings.ipAllowlistHint')}
          </span>
          {allowlistRefused ? (
            <span className="mt-1 block text-[10px] text-warn" role="alert">
              {allowlistEntry > 0
                ? t('settings.ipAllowlistInvalidEntry', {
                    entry: allowlistEntry,
                  })
                : t('settings.ipAllowlistInvalid')}
            </span>
          ) : null}
        </label>
        <label className="block">
          <span className="mb-1 block text-[10px] uppercase tracking-[0.14em] text-muted">
            {t('settings.audioQuality')}
          </span>
          <select
            className="field h-8 w-full px-2 text-[11px]"
            value={audioQuality}
            aria-label={t('settings.audioQuality')}
            onChange={(event) => {
              const next = event.target.value as AudioQuality
              setAudioQuality(next)
              void persist({ audioQuality: next })
            }}
          >
            {AUDIO_QUALITY_OPTIONS.map((option) => (
              <option key={option.value} value={option.value}>
                {t(option.labelKey)}
              </option>
            ))}
          </select>
          <span className="mt-1 block text-[10px] leading-relaxed text-muted">
            {t('settings.audioQualityHint')}
          </span>
        </label>
        <label className="block">
          <span className="mb-1 block text-[10px] uppercase tracking-[0.14em] text-muted">
            {t('settings.stunServer')}
          </span>
          <input
            className="field h-8 w-full px-2 font-mono text-[11px]"
            value={stunServer}
            onChange={(event) => setStunServer(event.target.value)}
            onBlur={() => void persist({ stunServer })}
            onKeyDown={(event) => {
              if (event.key === 'Enter') {
                event.preventDefault()
                void persist({ stunServer })
              }
            }}
            placeholder="stun.miwifi.com:3478"
            spellCheck={false}
          />
          <span className="mt-1 block text-[10px] leading-relaxed text-muted">
            {t('settings.stunServerHint')}
          </span>
        </label>
        <label className="block">
          <span className="mb-1 block text-[10px] uppercase tracking-[0.14em] text-muted">
            {t('settings.deviceName')}
          </span>
          <input
            value={name}
            onChange={(event) => setName(event.target.value)}
            className="field"
          />
        </label>
        <div className="text-[10px] leading-relaxed text-muted">
          {t('settings.autoSaveHint')}
        </div>
        <div className="flex items-center gap-2">
          <button
            type="button"
            onClick={() => void persist({ name })}
            className="btn"
          >
            {t('settings.apply')}
          </button>
          {restartKeys.size > 0 ? (
            <span className="text-[11px] text-warn">
              {t('settings.restartRequired')}
            </span>
          ) : note ? (
            <span className="text-[11px] text-muted">{note}</span>
          ) : null}
        </div>
      </div>

      <div className="space-y-2 rounded-lg border border-line bg-panel/60 p-3">
        <div className="text-[12px] text-ink">{t('settings.longTermCode')}</div>
        <div className="text-[11px] text-muted">{t('settings.longTermHint')}</div>
        {!local ? (
          <div className="text-[10px] leading-relaxed text-muted">
            {t('settings.codeLocalOnly')}
          </div>
        ) : null}
        <div className="flex items-center gap-2">
          <div className="flex-1 truncate rounded-md border border-line bg-surface px-2 py-1.5 font-mono text-[12px]">
            {showLongTerm ? settings.long_term_code : '••••••••'}
          </div>
          <button
            type="button"
            onClick={() => setShowLongTerm((value) => !value)}
            className="btn btn-quiet h-8 w-8 !px-0"
            title={showLongTerm ? t('home.hide') : t('home.show')}
            aria-label={showLongTerm ? t('home.hide') : t('home.show')}
          >
            {showLongTerm ? <EyeOff size={14} /> : <Eye size={14} />}
          </button>
          <button
            type="button"
            disabled={!local}
            onClick={() => void applyLongTerm('')}
            className="btn btn-quiet h-8 w-8 !px-0 disabled:opacity-40"
            title={local ? t('settings.generate') : t('settings.codeLocalOnly')}
            aria-label={t('settings.generate')}
          >
            <RefreshCw size={14} />
          </button>
        </div>
        <div className="flex items-center gap-2">
          <input
            value={longTerm}
            onChange={(event) => setLongTerm(event.target.value)}
            placeholder={
              local ? t('settings.newLongTerm') : t('settings.codeLocalOnly')
            }
            disabled={!local}
            className="field font-mono"
          />
          <button
            type="button"
            onClick={() => void applyLongTerm(longTerm)}
            disabled={!local || longTerm.trim() === ''}
            className="btn"
          >
            {t('settings.apply')}
          </button>
        </div>
      </div>

      <TwoFactorCard />

      <div className="space-y-2 rounded-lg border border-line bg-panel/60 p-3">
        <div className="text-[12px] text-ink">{t('settings.codePolicy')}</div>
        <label
          className={
            'flex items-center gap-2 text-[11px] ' +
            (settings.long_term_code ? 'text-muted' : 'text-muted opacity-50')
          }
        >
          <input
            type="checkbox"
            checked={singleEnabled}
            disabled={!local || !settings.long_term_code}
            onChange={(event) =>
              void applyPolicy(event.target.checked, multiEnabled)
            }
          />
          {t('settings.singleCodeEnabled')}
        </label>
        <div className="text-[10px] leading-relaxed text-muted">
          {t('settings.singleCodeNeedsLongTerm')}
        </div>
        <label className="flex items-center gap-2 text-[11px] text-muted">
          <input
            type="checkbox"
            checked={multiEnabled}
            disabled={!local}
            onChange={(event) =>
              void applyPolicy(singleEnabled, event.target.checked)
            }
          />
          {t('settings.multiCodeEnabled')}
        </label>
        <div className="text-[10px] leading-relaxed text-muted">
          {t('settings.multiCodeRotationHint')}
        </div>
      </div>

      <div className="space-y-2 rounded-lg border border-line bg-panel/60 p-3">
        <div className="text-[12px] text-ink">{t('settings.customMulti')}</div>
        <div className="text-[11px] text-muted">
          {t('settings.customMultiHint')}
        </div>
        <div className="grid grid-cols-[1fr_90px_auto] gap-2">
          <input
            value={customValue}
            onChange={(event) => setCustomValue(event.target.value)}
            placeholder="123456"
            className="field font-mono"
          />
          <input
            value={customUses}
            onChange={(event) => setCustomUses(event.target.value)}
            inputMode="numeric"
            className="field font-mono"
            aria-label={t('settings.uses')}
          />
          <button
            type="button"
            onClick={() => void applyCustomCode()}
            disabled={!local}
            className="btn"
          >
            {t('settings.apply')}
          </button>
        </div>
      </div>
    </div>
  )
}


/// Two-factor enrollment. The secret is shown once as an `otpauth://` URI the
/// user pastes (or scans) into an authenticator; the code they read back
/// confirms it, after which the host asks for a code at every login.
function TwoFactorCard() {
  const { t } = useTranslation()
  const token = useAppStore((state) => state.token)
  const [status, setStatus] = useState<{ enabled: boolean; uri: string } | null>(
    null,
  )
  const [code, setCode] = useState('')
  const [credential, setCredential] = useState('')
  const [note, setNote] = useState<string | null>(null)
  const [busy, setBusy] = useState(false)

  const reload = useCallback(async () => {
    if (!token) return
    try {
      const value = await fetchTwoFactor(token)
      setStatus({ enabled: value.enabled, uri: value.uri })
    } catch {
      setStatus(null)
    }
  }, [token])

  useEffect(() => {
    // The fetch resolves later, so the state write is not a render-phase
    // update; the flag keeps a fast token change from landing a stale answer.
    let cancelled = false
    void (async () => {
      if (!token) return
      try {
        const value = await fetchTwoFactor(token)
        if (!cancelled) setStatus({ enabled: value.enabled, uri: value.uri })
      } catch {
        if (!cancelled) setStatus(null)
      }
    })()
    return () => {
      cancelled = true
    }
  }, [token])

  const enable = async () => {
    if (!token) return
    setBusy(true)
    try {
      await enableTwoFactor(token, code.trim())
      setNote(t('settings.twoFactorEnabled'))
      setCode('')
      await reload()
    } catch {
      setNote(t('settings.twoFactorBadCode'))
    } finally {
      setBusy(false)
    }
  }

  const disable = async () => {
    if (!token) return
    setBusy(true)
    try {
      await disableTwoFactor(token, credential.trim())
      setNote(t('settings.twoFactorDisabled'))
      setCredential('')
      await reload()
    } catch {
      setNote(t('settings.twoFactorBadCode'))
    } finally {
      setBusy(false)
    }
  }

  if (status === null) return null

  return (
    <div className="space-y-2 rounded-lg border border-line bg-panel/60 p-3">
      <div className="flex items-center justify-between gap-3">
        <div>
          <div className="text-[12px] text-ink">{t('settings.twoFactor')}</div>
          <div className="mt-0.5 text-[11px] text-muted">
            {status.enabled
              ? t('settings.twoFactorOn')
              : t('settings.twoFactorOff')}
          </div>
        </div>
        <span
          className={
            'rounded-md px-2 py-0.5 text-[10px] ' +
            (status.enabled
              ? 'bg-accent/15 text-accent'
              : 'bg-panel text-muted')
          }
        >
          {status.enabled ? 'ON' : 'OFF'}
        </span>
      </div>

      {status.enabled ? (
        <div className="flex items-center gap-2">
          <input
            value={credential}
            onChange={(event) => setCredential(event.target.value)}
            placeholder={t('settings.twoFactorCredential')}
            className="field font-mono"
          />
          <button
            type="button"
            onClick={() => void disable()}
            disabled={busy || credential.trim() === ''}
            className="btn"
          >
            {t('settings.disable')}
          </button>
        </div>
      ) : (
        <>
          <div className="text-[11px] text-muted">{t('settings.twoFactorScan')}</div>
          <code className="block break-all rounded-md border border-line bg-surface px-2 py-1.5 font-mono text-[11px] text-ink">
            {status.uri === '' ? t('settings.twoFactorNoSecret') : status.uri}
          </code>
          <div className="flex items-center gap-2">
            <input
              value={code}
              onChange={(event) =>
                setCode(event.target.value.replace(/[^0-9]/g, '').slice(0, 6))
              }
              inputMode="numeric"
              placeholder="123456"
              className="field font-mono"
            />
            <button
              type="button"
              onClick={() => void enable()}
              disabled={busy || code.trim().length !== 6}
              className="btn"
            >
              {t('settings.enable')}
            </button>
          </div>
        </>
      )}
      {note ? <div className="text-[11px] text-muted">{note}</div> : null}
    </div>
  )
}

function ServerControls() {
  const { t } = useTranslation()
  const token = useAppStore((state) => state.token)
  const localMode = useAppStore((state) => state.localMode)
  const setServerEnabled = useAppStore((state) => state.setServerEnabled)
  const setDomain = useAppStore((state) => state.setDomain)
  const [url, setUrl] = useState('')
  const [invite, setInvite] = useState('')
  const [ca, setCa] = useState('')
  const [status, setStatus] = useState<ServerConfig | null>(null)
  const [note, setNote] = useState<string | null>(null)
  const [busy, setBusy] = useState(false)
  const [serverBusy, setServerBusy] = useState(false)
  const [domainInput, setDomainInput] = useState('')
  const [domainBusy, setDomainBusy] = useState(false)
  const [copied, setCopied] = useState(false)
  const initialized = useRef(false)

  const load = useCallback(async () => {
    if (!token) return
    try {
      const next = await fetchServerConfig(token)
      setStatus(next)
      if (!initialized.current) {
        // The built-in default is not a custom URL; showing it here made a
        // plain save pin the default as if the user had typed it.
        setUrl(next.custom_url ?? next.url)
        setInvite(next.invite)
        setCa(next.ca)
        initialized.current = true
      }
    } catch {
      // The core may still be booting.
    }
  }, [token])

  useEffect(() => {
    const initial = window.setTimeout(() => void load(), 0)
    const timer = window.setInterval(() => void load(), 2000)
    return () => {
      window.clearTimeout(initial)
      window.clearInterval(timer)
    }
  }, [load])

  const save = async (nextUrl: string) => {
    if (!token) return
    setBusy(true)
    setNote(null)
    try {
      const next = await postServerConfig(
        token,
        nextUrl.trim(),
        invite.trim(),
        ca.trim(),
      )
      setStatus(next)
      setUrl(next.custom_url ?? next.url)
      setNote(t('settings.saved'))
    } catch {
      setNote(t('error.settings_failed'))
    } finally {
      setBusy(false)
    }
  }

  const copyId = async () => {
    const value = publicDeviceId(status)
    if (!value) return
    try {
      await navigator.clipboard.writeText(value)
      setCopied(true)
      window.setTimeout(() => setCopied(false), 1500)
    } catch {
      // Clipboard access can be denied; the ID is still visible.
    }
  }

  const enabled = status?.enabled ?? true
  const registered = status?.registered ?? false
  const domainCode = status?.domain ?? ''
  const domainValid = status?.domain_valid ?? false
  const domainShown =
    domainCode.length === 9
      ? `${domainCode.slice(0, 3)}-${domainCode.slice(3, 6)}-${domainCode.slice(6)}`
      : domainCode

  const toggleServer = async (next: boolean) => {
    if (serverBusy || !localMode) return
    setServerBusy(true)
    const ok = await setServerEnabled(next)
    setServerBusy(false)
    setNote(ok ? t('settings.saved') : t('error.settings_failed'))
    if (ok) void load()
  }

  const copyDomain = async () => {
    if (!domainCode) return
    try {
      await navigator.clipboard.writeText(domainCode)
      setNote(t('settings.domainCopied'))
    } catch {
      // Clipboard access can be denied; the code is still visible.
    }
  }

  const rotateDomain = async () => {
    if (domainBusy || !registered) return
    if (!window.confirm(t('settings.domainRotateConfirm'))) return
    setDomainBusy(true)
    const result = await setDomain('rotate')
    setDomainBusy(false)
    setNote(
      result === 'ok'
        ? t('settings.domainRotated')
        : t('error.settings_failed'),
    )
    if (result === 'ok') void load()
  }

  const joinDomain = async () => {
    if (domainBusy || !registered) return
    const value = domainInput.trim()
    if (!value) return
    setDomainBusy(true)
    const result = await setDomain('join', value)
    setDomainBusy(false)
    if (result === 'ok') {
      setDomainInput('')
      setNote(t('settings.domainJoined'))
      void load()
    } else if (result === 'unknown_domain') {
      setNote(t('settings.domainUnknown'))
    } else {
      setNote(t('error.settings_failed'))
    }
  }

  return (
    <div className="mt-2 space-y-3 border-t border-line-soft pt-4">
      <div className="flex items-center gap-2 text-[12px] font-medium text-ink">
        <Server size={14} className="text-accent" />
        {t('settings.server')}
      </div>
      <p className="text-[11px] leading-relaxed text-muted">
        {t('settings.serverHint')}
      </p>
      <label className="block">
        <span className="mb-1 block text-[10px] uppercase tracking-[0.16em] text-muted">
          {t('settings.serverUrl')}
        </span>
        <input
          value={url}
          onChange={(event) => setUrl(event.target.value)}
          className="field font-mono text-[12px]"
          placeholder={status?.default_url || 'https://molink.ssvr.top:28430'}
          spellCheck={false}
          autoComplete="off"
        />
        {status?.using_default ? (
          <span className="mt-1 block text-[10px] text-muted">
            {t('settings.serverUsingDefault', { url: status.default_url })}
          </span>
        ) : null}
      </label>
      <label className="block">
        <span className="mb-1 block text-[10px] uppercase tracking-[0.16em] text-muted">
          {t('settings.serverInvite')}
        </span>
        <input
          value={invite}
          onChange={(event) => setInvite(event.target.value)}
          className="field font-mono text-[12px]"
          placeholder={t('settings.serverInviteHint')}
          spellCheck={false}
          autoComplete="off"
        />
      </label>
      <label className="block">
        <span className="mb-1 block text-[10px] uppercase tracking-[0.16em] text-muted">
          {t('settings.serverCa')}
        </span>
        <input
          value={ca}
          onChange={(event) => setCa(event.target.value)}
          className="field font-mono text-[12px]"
          placeholder="/etc/ssl/private/molink-ca.pem"
          spellCheck={false}
          autoComplete="off"
        />
        <span className="mt-1 block text-[10px] text-muted">
          {t('settings.serverCaHint')}
        </span>
      </label>
    <div className="flex flex-wrap gap-2">
      <button
        type="button"
        disabled={busy || !localMode}
        title={localMode ? undefined : t('settings.serverLocalOnly')}
        onClick={() => void save(url)}
        className="btn btn-primary h-8 px-3 text-[11px]"
      >
        {t('settings.serverSave')}
      </button>
      <button
        type="button"
        disabled={busy || !localMode}
        title={localMode ? undefined : t('settings.serverLocalOnly')}
        onClick={() => void save('')}
        className="btn h-8 px-3 text-[11px]"
      >
        {t('settings.serverClear')}
      </button>
      {!localMode ? (
        <span className="self-center text-[10px] text-muted">
          {t('settings.serverLocalOnly')}
        </span>
      ) : null}
    </div>
      {note ? <div className="text-[11px] text-muted">{note}</div> : null}
      {status ? (
        <div className="rounded-lg border border-line bg-panel/50 p-3 text-[11px]">
          <div className="flex flex-wrap items-center gap-1.5">
            <span className={status.registered ? 'chip chip-on' : 'chip'}>
              {status.registered
                ? t('settings.serverRegistered')
                : t('settings.serverUnregistered')}
            </span>
            {status.registered ? (
              <span className={status.online ? 'chip chip-on' : 'chip'}>
                {status.online
                  ? t('settings.serverOnline')
                  : t('settings.serverOffline')}
              </span>
            ) : null}
          </div>
          {status.registered ? (
            <div className="mt-2 flex items-center gap-2">
              <span className="text-muted">{t('settings.serverId')}</span>
              <span className="font-mono text-[12px] text-ink">
                {publicDeviceId(status)}
              </span>
              <button
                type="button"
                onClick={() => void copyId()}
                className="grid h-6 w-6 place-items-center rounded text-muted transition hover:bg-panel hover:text-ink"
                title={t('home.copy')}
                aria-label={t('home.copy')}
              >
                <Copy size={12} className={copied ? 'text-accent' : ''} />
              </button>
            </div>
          ) : null}
          {status.last_error ? (
            <div className="mt-2 break-words rounded-lg border border-danger/35 bg-danger/10 px-2.5 py-1.5 text-[11px] text-danger">
              {status.last_error}
            </div>
          ) : null}
        </div>
      ) : null}
      <div className="flex items-center justify-between gap-3 rounded-lg border border-line-soft px-3 py-2">
        <div className="min-w-0">
          <div className="text-[11px] text-ink">{t('settings.serverEnabled')}</div>
          <div className="text-[10px] leading-relaxed text-muted">
            {localMode
              ? t('settings.serverEnabledHint')
              : t('settings.serverLocalOnly')}
          </div>
        </div>
        <Switch
          checked={enabled}
          disabled={serverBusy || !localMode}
          onChange={(value) => void toggleServer(value)}
          label={t('settings.serverEnabled')}
        />
      </div>

      <div className="rounded-lg border border-line bg-panel/50 p-3 text-[11px]">
        <div className="flex items-center justify-between gap-2">
          <span className="text-[11px] text-ink">{t('settings.domain')}</span>
          <div className="flex items-center gap-1">
            <button
              type="button"
              className="grid h-6 w-6 place-items-center rounded text-muted transition hover:bg-panel hover:text-ink disabled:opacity-40"
              onClick={() => void copyDomain()}
              title={t('settings.domainCopy')}
              disabled={!domainCode}
            >
              <Copy size={12} />
            </button>
            <button
              type="button"
              className="grid h-6 w-6 place-items-center rounded text-muted transition hover:bg-panel hover:text-ink disabled:opacity-40"
              onClick={() => void rotateDomain()}
              title={
                localMode
                  ? t('settings.domainRotate')
                  : t('settings.serverLocalOnly')
              }
              disabled={!localMode || !enabled || !registered || domainBusy}
            >
              <RefreshCw size={12} />
            </button>
          </div>
        </div>
        <div className="mt-1 flex items-baseline gap-2">
          <span className="font-mono text-[14px] font-semibold tracking-[.12em] text-ink">
            {domainShown || '—'}
          </span>
          <span
            className={
              'text-[10px] ' +
              (!enabled
                ? 'text-muted'
                : !domainCode
                  ? 'text-muted'
                  : domainValid
                    ? 'text-accent'
                    : 'text-warn')
            }
          >
            {!enabled
              ? t('settings.serverDisabled')
              : !domainCode
                ? t('settings.domainPending')
                : domainValid
                  ? t('settings.domainActive')
                  : t('settings.domainRevoked')}
          </span>
        </div>
        <div className="mt-2 flex items-center gap-1.5">
          <input
            className="field h-7 min-w-0 flex-1 px-2 font-mono text-[11px] uppercase"
            value={domainInput}
            onChange={(event) => setDomainInput(event.target.value)}
            placeholder={t('settings.domainJoinPlaceholder')}
            maxLength={13}
            spellCheck={false}
            disabled={!localMode || !enabled || !registered || domainBusy}
          />
          <button
            type="button"
            className="btn h-7 shrink-0 px-2 text-[10px]"
            onClick={() => void joinDomain()}
            disabled={
              !localMode ||
              !enabled ||
              !registered ||
              domainBusy ||
              domainInput.trim() === ''
            }
          >
            {t('settings.domainJoin')}
          </button>
        </div>
        <div className="mt-1 text-[10px] leading-relaxed text-muted">
          {localMode ? t('settings.domainHint') : t('settings.serverLocalOnly')}
        </div>
      </div>

      <p className="text-[10px] leading-relaxed text-muted">
        {t('settings.serverTlsHint')}
      </p>
    </div>
  )
}

type SettingsSection =
  | 'general'
  | 'security'
  | 'telegram'
  | 'network'
  | 'portmap'
  | 'display'
  | 'service'
  | 'about'
  /// Not in the nav: this page is reached from the low-contrast footer entry
  /// so the log surface stays out of the way during normal use.
  | 'logs'

const SETTINGS_SECTIONS: {
  id: SettingsSection
  label: string
  icon: typeof Settings2
}[] = [
  { id: 'general', label: 'settings.tabGeneral', icon: Settings2 },
  { id: 'security', label: 'settings.tabSecurity', icon: ShieldCheck },
  { id: 'telegram', label: 'settings.tabTelegram', icon: Send },
  { id: 'network', label: 'settings.tabNetwork', icon: Network },
  { id: 'portmap', label: 'settings.tabPortmap', icon: ArrowLeftRight },
  { id: 'display', label: 'settings.tabDisplay', icon: Monitor },
  { id: 'service', label: 'settings.tabService', icon: Server },
  { id: 'about', label: 'settings.tabAbout', icon: Info },
]

export function SettingsPanel() {
  const { t } = useTranslation()
  const open = useAppStore((state) => state.settingsOpen)
  const setOpen = useAppStore((state) => state.setSettingsOpen)
  const localMode = useAppStore((state) => state.localMode)
  const security = useAppStore((state) => state.security)
  const refreshSecurity = useAppStore((state) => state.refreshSecurity)
  const saveSecurity = useAppStore((state) => state.saveSecurity)
  const setLongTermCode = useAppStore((state) => state.setLongTermCode)
  const setAuthCode = useAppStore((state) => state.setAuthCode)
  const device = useAppStore((state) => state.device)
  const token = useAppStore((state) => state.token)
  const setCodePolicy = useAppStore((state) => state.setCodePolicy)
  const [section, setSection] = useState<SettingsSection>('general')
  // `undefined` means no answer yet; null means the fetch failed or the core
  // is too old to know `/api/telegram/bind`. The nav dot stays muted then.
  const [telegramBind, setTelegramBind] = useState<
    TelegramBind | null | undefined
  >(undefined)
  const [telegramHintKey, setTelegramHintKey] = useState('telegram.loading')
  const onTelegramStatus = useCallback(
    (bind: TelegramBind | null, hintKey?: string) => {
      setTelegramBind(bind)
      setTelegramHintKey(hintKey ?? 'telegram.loading')
    },
    [],
  )
  const telegramStatus = telegramNavStatus(telegramBind, telegramHintKey)
  const telegramTitle = telegramStatus.chatId
    ? t('telegram.chat', { id: telegramStatus.chatId })
    : t(telegramStatus.hintKey)

  useEffect(() => {
    if (!open || !localMode) return
    let cancelled = false
    void fetchTelegramBind(token ?? '').then(
      (next) => {
        if (!cancelled) onTelegramStatus(next)
      },
      () => {
        if (!cancelled) {
          setTelegramBind(null)
          setTelegramHintKey('telegram.error')
        }
      },
    )
    return () => {
      cancelled = true
    }
  }, [open, localMode, token, onTelegramStatus])

  useEffect(() => {
    if (!open) return
    const onKey = (event: KeyboardEvent) => {
      if (event.key === 'Escape') setOpen(false)
    }
    window.addEventListener('keydown', onKey)
    return () => window.removeEventListener('keydown', onKey)
  }, [open, setOpen])

  useEffect(() => {
    if (open) void refreshSecurity()
  }, [open, refreshSecurity])

  if (!open) return null

  return (
    <div
      data-local-input="true"
      className="fixed inset-0 z-50 flex items-center justify-center bg-black/35 p-4 backdrop-blur-sm"
      onMouseDown={(event) => {
        if (event.target === event.currentTarget) setOpen(false)
      }}
    >
      <div className="flex max-h-[90vh] w-full max-w-3xl flex-col overflow-hidden rounded-2xl border border-line bg-surface shadow-2xl">
        <div className="flex shrink-0 items-center justify-between border-b border-line-soft px-5 py-3">
          <div className="flex items-center gap-2">
            <Settings2 size={16} className="text-accent" />
            <h2 className="text-base font-semibold">{t('settings.title')}</h2>
          </div>
          <button
            type="button"
            onClick={() => setOpen(false)}
            aria-label={t('settings.close')}
            className="grid h-8 w-8 place-items-center rounded-lg text-muted transition hover:bg-panel hover:text-ink"
          >
            <X size={16} />
          </button>
        </div>

        <div className="flex min-h-0 flex-1 flex-col md:flex-row">
          <nav className="flex shrink-0 gap-1 overflow-x-auto border-b border-line-soft bg-panel/30 p-2 md:w-44 md:flex-col md:border-b-0 md:border-r">
            {SETTINGS_SECTIONS.map(({ id, label, icon: Icon }) => (
              <button
                key={id}
                type="button"
                onClick={() => setSection(id)}
                aria-current={section === id ? 'page' : undefined}
                title={
                  id === 'telegram' && localMode ? telegramTitle : undefined
                }
                className={
                  'flex shrink-0 items-center gap-2 rounded-lg px-3 py-2 text-left text-[12px] transition ' +
                  (section === id
                    ? 'bg-accent-soft font-medium text-accent'
                    : 'text-muted hover:bg-panel hover:text-ink')
                }
              >
                <Icon size={15} />
                {t(label)}
                {id === 'telegram' && localMode ? (
                  <span
                    aria-hidden="true"
                    data-telegram-state={telegramStatus.state}
                    className={`ml-auto h-1.5 w-1.5 shrink-0 rounded-full ${telegramStatus.tone}`}
                  />
                ) : null}
              </button>
            ))}
          </nav>

          <div className="min-h-0 flex-1 overflow-y-auto p-5">
            {section === 'general' ? (
              <PreferencesControls section="general" />
            ) : null}

            {section === 'security' ? (
              security ? (
                <SecurityControls
                  key={`${security.allow_remote_access}:${security.allow_web_client}:${security.discovery_enabled}:${security.allow_sync_between_sessions}:${security.terminal_enabled}:${security.show_remote_cursor}:${security.encrypt_remote}:${security.encrypt_lan}:${security.audio_quality ?? 'balanced'}:${restartRequiredKeys(security).join(',')}:${security.device_name}:${security.long_term_code}:${security.ip_allowlist ?? ''}`}
                  settings={security}
                  onSave={saveSecurity}
                  onLongTerm={setLongTermCode}
                  onCustomCode={(uses, value) =>
                    setAuthCode('multi', uses, value)
                  }
                  code={device?.code ?? null}
                  onCodePolicy={setCodePolicy}
                  local={localMode}
                />
              ) : (
                <p className="text-[12px] leading-relaxed text-muted">
                  {t('settings.localOnly')}
                </p>
              )
            ) : null}

            {section === 'telegram' ? (
              localMode ? (
                <TelegramPanel onStatus={onTelegramStatus} />
              ) : (
                <p className="text-[12px] leading-relaxed text-muted">
                  {t('settings.localOnly')}
                </p>
              )
            ) : null}

            {section === 'network' ? (
              <div className="space-y-5">
                <PreferencesControls section="network" />
                <ServerControls />
              </div>
            ) : null}

            {section === 'portmap' ? <PortMapPanel /> : null}

            {section === 'display' ? (
              <PreferencesControls section="display" />
            ) : null}

            {section === 'service' ? (
              <PreferencesControls section="service" />
            ) : null}

            {section === 'about' ? <AboutPanel /> : null}

            {section === 'logs' ? (
              <DiagLogPanel onBack={() => setSection('general')} />
            ) : null}
          </div>
        </div>

        <div className="flex shrink-0 items-center border-t border-line-soft px-4 py-1">
          <button
            type="button"
            onClick={() => setSection('logs')}
            aria-pressed={section === 'logs'}
            className={
              'inline-flex items-center gap-1 rounded px-1.5 py-1 text-[10px] transition ' +
              (section === 'logs'
                ? 'text-accent'
                : 'text-muted opacity-60 hover:opacity-100 hover:text-ink')
            }
          >
            <ScrollText size={11} />
            {t('diagnostics.open')}
          </button>
        </div>
      </div>
    </div>
  )
}
