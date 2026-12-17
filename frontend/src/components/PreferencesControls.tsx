import {
  Check,
  ClipboardCopy,
  Cpu,
  Focus,
  FolderOpen,
  FolderSearch,
  Gauge,
  HardDrive,
  KeyRound,
  Keyboard,
  Languages,
  LayoutGrid,
  Moon,
  MousePointer2,
  Network,
  Sun,
  Timer,
  Volume2,
  Waves,
  X,
} from 'lucide-react'
import { useEffect, useState, type ReactNode } from 'react'
import { useTranslation } from 'react-i18next'
import { setLanguage } from '../i18n'
import {
  fetchAv1Settings,
  postAv1Settings,
  type Av1Settings,
  type FamilyPreference,
  type SecuritySettings,
  type ServerState,
  restartRequiredKeys,
} from '../lib/api'
import {
  SESSION_PRESETS,
  isExplicitStreamCodec,
  presetPlan,
  type SessionPresetId,
} from '../lib/session-presets'
import {
  keyboardGrabApplicable,
  keyboardGrabAvailable,
  onShellDirectoryPicked,
  openFolder,
  requestShellDirectoryPick,
  shellDirectoryPickerCapable,
  subscribeKeyboardGrab,
} from '../lib/shell'
import {
  DEFAULT_VIDEO_MODE,
  VIDEO_MODE_OPTIONS,
  normalizeVideoMode,
  type VideoMode,
} from '../lib/video-mode'
import { useAppStore, type Theme } from '../store/app'
import { ServicePanel } from './ServicePanel'
import { WindowsSessionsPanel } from './WindowsSessionsPanel'

function Segment<T extends string>({
  value,
  options,
  onChange,
}: {
  value: T
  options: { value: T; label: string; icon?: ReactNode }[]
  onChange: (value: T) => void
}) {
  return (
    <div className="flex rounded-lg border border-line bg-panel p-1">
      {options.map((option) => (
        <button
          key={option.value}
          type="button"
          onClick={() => onChange(option.value)}
          className={
            'flex flex-1 items-center justify-center gap-1.5 rounded-md px-3 py-1.5 text-[12px] transition ' +
            (value === option.value
              ? 'bg-surface text-accent shadow-sm'
              : 'text-muted hover:text-ink')
          }
        >
          {option.icon}
          {option.label}
        </button>
      ))}
    </div>
  )
}

function Toggle({
  checked,
  onChange,
  label,
  disabled = false,
}: {
  checked: boolean
  onChange: (checked: boolean) => void
  label: string
  disabled?: boolean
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
        (checked
          ? 'border-accent/50 bg-accent/80'
          : 'border-line bg-panel') +
        (disabled ? ' cursor-not-allowed opacity-40' : '')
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

function NetworkPortSettings({
  server,
  onSave,
}: {
  server: ServerState
  onSave: (tcp: number, udp: number) => Promise<boolean>
}) {
  const { t } = useTranslation()
  const [tcpPort, setTcpPort] = useState(String(server.tcp_port))
  const [udpPort, setUdpPort] = useState(String(server.udp_port))
  const [note, setNote] = useState<string | null>(null)

  const save = async () => {
    const tcp = Number(tcpPort)
    const udp = Number(udpPort)
    if (
      !Number.isInteger(tcp) ||
      tcp < 1 ||
      tcp > 65535 ||
      !Number.isInteger(udp) ||
      udp < 1 ||
      udp > 65535
    ) {
      setNote(t('error.invalid_port'))
      return
    }
    const saved = await onSave(tcp, udp)
    setNote(saved ? null : t('error.settings_failed'))
  }

  return (
    <div className="space-y-2">
      <div className="flex items-center gap-2 text-[12px] font-medium text-ink">
        <Network size={14} className="text-accent" />
        {t('settings.network')}
      </div>
      <div className="grid grid-cols-2 gap-2">
        <label className="block">
          <span className="mb-1 block text-[10px] uppercase tracking-[0.14em] text-muted">
            {t('settings.tcpPort')}
          </span>
          <input
            value={tcpPort}
            onChange={(event) => setTcpPort(event.target.value)}
            inputMode="numeric"
            className="field font-mono"
          />
        </label>
        <label className="block">
          <span className="mb-1 block text-[10px] uppercase tracking-[0.14em] text-muted">
            {t('settings.udpPort')}
          </span>
          <input
            value={udpPort}
            onChange={(event) => setUdpPort(event.target.value)}
            inputMode="numeric"
            className="field font-mono"
          />
        </label>
      </div>
      <div className="flex items-center gap-2">
        <button type="button" onClick={() => void save()} className="btn">
          <Check size={13} />
          {t('settings.savePorts')}
        </button>
        {server.restart_required ? (
          <span className="text-[11px] text-warn">
            {t('settings.restartRequired')}
          </span>
        ) : note ? (
          <span className="text-[11px] text-muted">{note}</span>
        ) : null}
      </div>
      <p className="text-[11px] leading-relaxed text-muted">
        {t('settings.networkHint')}
      </p>
    </div>
  )
}

function NetworkFamilyControls({
  security,
  onSave,
}: {
  security: SecuritySettings
  onSave: (values: {
    ipv6Enabled?: boolean
    familyPreference?: FamilyPreference
  }) => Promise<boolean>
}) {
  const { t } = useTranslation()
  const savedIpv6 = security.network?.ipv6_enabled !== false
  const savedPreference: FamilyPreference =
    security.network?.family_preference ?? 'auto'
  // Optimistic draft on top of the store's saved values. Clearing the
  // changed keys after the request settles reverts a failure and shows the
  // server's answer on success without an effect-synced copy of the props.
  const [draft, setDraft] = useState<{
    ipv6Enabled?: boolean
    familyPreference?: FamilyPreference
  }>({})
  const [note, setNote] = useState<string | null>(null)
  const ipv6Enabled = draft.ipv6Enabled ?? savedIpv6
  const preference = draft.familyPreference ?? savedPreference

  const apply = async (values: {
    ipv6Enabled?: boolean
    familyPreference?: FamilyPreference
  }) => {
    setDraft((current) => ({ ...current, ...values }))
    const ok = await onSave(values)
    setDraft((current) => {
      const next = { ...current }
      if (values.ipv6Enabled !== undefined) delete next.ipv6Enabled
      if (values.familyPreference !== undefined) delete next.familyPreference
      return next
    })
    setNote(ok ? t('settings.applied') : t('error.settings_failed'))
    return ok
  }

  return (
    <div className="space-y-2">
      <div className="flex items-center gap-2 text-[12px] font-medium text-ink">
        <Network size={14} className="text-accent" />
        {t('settings.familyPolicy')}
      </div>
      <div className="space-y-3 rounded-lg border border-line bg-panel/60 p-3">
        <div className="flex items-start justify-between gap-3">
          <div>
            <div className="text-[12px] text-ink">
              {t('settings.ipv6Enabled')}
            </div>
            <div className="mt-0.5 text-[11px] text-muted">
              {t('settings.ipv6EnabledHint')}
            </div>
          </div>
          <Toggle
            checked={ipv6Enabled}
            onChange={(value) => {
              void apply({ ipv6Enabled: value })
            }}
            label={t('settings.ipv6Enabled')}
          />
        </div>
        <label className="block">
          <span className="mb-1 block text-[10px] uppercase tracking-[0.14em] text-muted">
            {t('settings.familyPreference')}
          </span>
          <select
            className="field h-8 w-full px-2 text-[11px]"
            value={preference}
            onChange={(event) => {
              const next = event.target.value as FamilyPreference
              void apply({ familyPreference: next })
            }}
          >
            <option value="auto">{t('settings.familyAuto')}</option>
            <option value="ipv6">{t('settings.familyIpv6')}</option>
            <option value="ipv4">{t('settings.familyIpv4')}</option>
          </select>
        </label>
        <p className="text-[11px] leading-relaxed text-muted">
          {t('settings.familyHint')}
        </p>
        {note ? (
          <div className="text-[11px] text-muted" role="status">
            {note}
          </div>
        ) : null}
      </div>
    </div>
  )
}

/// Storage location for files received from remote devices. The core owns the
/// layout (`<root>/<device id>/<date>/`); this control only edits the root.
function StorageControls({ security }: { security: SecuritySettings }) {
  const { t } = useTranslation()
  const saveDownloadRoot = useAppStore((state) => state.saveDownloadRoot)
  // Initialised once from the loaded settings: the panel only mounts this
  // control after /api/settings answered, so there is no empty flash. A
  // successful save leaves the typed value in place while the store receives
  // the canonical response.
  const [root, setRoot] = useState(security.download_root ?? '')
  const [note, setNote] = useState<string | null>(null)
  const [busy, setBusy] = useState(false)

  // The native folder picker answers later with an absolute path.
  useEffect(
    () =>
      onShellDirectoryPicked((path) => {
        setRoot(path)
        setNote(null)
      }),
    [],
  )

  const savedRoot = security.download_root ?? ''
  const defaultRoot = security.download_root_default ?? ''
  const canBrowse = shellDirectoryPickerCapable()

  const failureText = (reason: string | undefined): string => {
    switch (reason) {
      case 'empty':
        return t('settings.storageEmpty')
      case 'relative_path':
        return t('settings.storageRelative')
      case 'system_directory':
        return t('settings.storageSystem')
      case 'install_directory':
        return t('settings.storageInstall')
      case 'not_a_directory':
        return t('settings.storageNotDirectory')
      case 'not_writable':
        return t('settings.storageNotWritable')
      default:
        return t('error.settings_failed')
    }
  }

  const save = async () => {
    const value = root.trim()
    if (value === '') {
      setNote(t('settings.storageEmpty'))
      return
    }
    setBusy(true)
    const result = await saveDownloadRoot(value)
    setBusy(false)
    setNote(
      result.ok
        ? t('settings.storageSaved')
        : failureText(result.reason || result.code),
    )
  }

  const browse = () => {
    if (!requestShellDirectoryPick()) {
      setNote(t('settings.storageBrowseUnavailable'))
      return
    }
    setNote(t('settings.storageBrowsePending'))
  }

  const open = () => {
    if (!openFolder(savedRoot || root.trim())) {
      setNote(t('settings.storageOpenUnavailable'))
    }
  }

  const changed = root.trim() !== '' && root.trim() !== savedRoot
  return (
    <div className="space-y-2">
      <div className="flex items-center gap-2 text-[12px] font-medium text-ink">
        <HardDrive size={14} className="text-accent" />
        {t('settings.storage')}
      </div>
      <p className="text-[11px] leading-relaxed text-muted">
        {t('settings.storageHint')}
      </p>
      <label className="block">
        <span className="mb-1 block text-[10px] uppercase tracking-[0.14em] text-muted">
          {t('settings.storageCurrent')}
        </span>
        <input
          value={root}
          onChange={(event) => {
            setRoot(event.target.value)
            setNote(null)
          }}
          placeholder={defaultRoot}
          spellCheck={false}
          autoComplete="off"
          className="field font-mono"
        />
      </label>
      <div className="flex flex-wrap items-center gap-2">
        <button
          type="button"
          onClick={() => void save()}
          disabled={busy || !changed}
          className="btn"
        >
          <Check size={13} />
          {t('settings.storageSave')}
        </button>
        <button
          type="button"
          onClick={browse}
          disabled={!canBrowse}
          title={canBrowse ? undefined : t('settings.storageBrowseUnavailable')}
          className="btn"
        >
          <FolderSearch size={13} />
          {t('settings.storageBrowse')}
        </button>
        <button type="button" onClick={open} className="btn">
          <FolderOpen size={13} />
          {t('settings.storageOpen')}
        </button>
      </div>
      {note ? <p className="text-[11px] text-muted">{note}</p> : null}
      {defaultRoot !== '' && defaultRoot !== savedRoot ? (
        <p className="text-[10px] leading-relaxed text-muted">
          {t('settings.storageDefault', { path: defaultRoot })}
        </p>
      ) : null}
    </div>
  )
}

/// The six viewer-owned tiers. This is the default *for this machine when it
/// is the controller*; a per-host choice saved in the session wins over it.
const QUALITY_PRESETS: {
  value: SessionPresetId
  label: string
  description: string
}[] = SESSION_PRESETS.map((value) => {
  const plan = presetPlan(value)
  return {
    value,
    label: plan.labelKey,
    description: plan.descriptionKey,
  }
})

const QUALITY_LABEL_KEYS: Record<string, string> = {
  turbo: 'session.qualityTurbo',
  smooth: 'session.qualitySmooth',
  balanced: 'session.qualityBalanced',
  quality: 'session.qualityHigh',
  raw: 'session.qualityLossless',
  auto: 'session.qualityAuto',
}

const AV1_SPEEDS: { value: Av1Settings['speed']; label: string }[] = [
  { value: 'auto', label: 'settings.av1SpeedAuto' },
  { value: 'fast', label: 'settings.av1SpeedFast' },
  { value: 'balanced', label: 'settings.av1SpeedBalanced' },
  { value: 'quality', label: 'settings.av1SpeedQuality' },
]

/// Host-side AV1 encoder preferences. The encoder runs on the machine that
/// produces the picture, so this panel is only rendered for the local core.
function Av1Controls({
  token,
  local,
}: {
  token: string
  /// The settings page runs on the host's own browser. A remote session can
  /// read and save the encoder preferences too (the core gates writes by the
  /// bearer token); the flag only changes the wording around the panel.
  local: boolean
}) {
  const { t } = useTranslation()
  const [data, setData] = useState<Av1Settings | null>(null)
  const [videoMode, setVideoMode] = useState<VideoMode>(DEFAULT_VIDEO_MODE)
  const [device, setDevice] = useState('auto')
  const [speed, setSpeed] = useState<Av1Settings['speed']>('auto')
  const [autoParams, setAutoParams] = useState(true)
  const [qp, setQp] = useState(24)
  const [maxArea, setMaxArea] = useState(35)
  const [threads, setThreads] = useState(4)
  const [keyframeInterval, setKeyframeInterval] = useState(0)
  const [codecPreference, setCodecPreference] = useState('auto')
  const [busy, setBusy] = useState(false)
  const [note, setNote] = useState<'saved' | 'failed' | null>(null)

  const apply = (next: Av1Settings) => {
    setData(next)
    setVideoMode(normalizeVideoMode(next.video_mode))
    setDevice(next.device)
    setSpeed(next.speed)
    const automatic =
      next.qp === 0 && next.max_area_percent === 0 && next.threads === 0
    setAutoParams(automatic)
    setQp(next.effective?.qp ?? 24)
    setMaxArea(next.effective?.max_area_percent ?? 35)
    setThreads(next.effective?.threads ?? 4)
    setKeyframeInterval(next.keyframe_interval_seconds ?? 0)
    setCodecPreference(next.codec_preference ?? 'auto')
  }

  useEffect(() => {
    if (!token) return
    let cancelled = false
    fetchAv1Settings(token)
      .then((next) => {
        if (!cancelled) apply(next)
      })
      .catch(() => undefined)
    return () => {
      cancelled = true
    }
  }, [token])

  const save = async () => {
    setBusy(true)
    setNote(null)
    try {
      const next = await postAv1Settings(token, {
        video_mode: videoMode,
        device,
        speed,
        qp: autoParams ? 0 : qp,
        max_area_percent: autoParams ? 0 : maxArea,
        threads: autoParams ? 0 : threads,
        keyframe_interval_seconds: keyframeInterval,
        stream_codec: codecPreference,
      })
      apply(next)
      setNote('saved')
    } catch {
      setNote('failed')
    } finally {
      setBusy(false)
    }
  }

  if (!data) return null

  const codecExplicit = isExplicitStreamCodec(codecPreference)
  const codecHostAvailable = !codecExplicit || !data.encoders ||
    data.encoders.some(
      (encoder) =>
        encoder.available &&
        encoder[codecPreference as 'av1' | 'h264' | 'vp9' | 'vp8'] === true,
    )

  const keyframeOptions = [0, 1, 2, 3, 5, 10, 15, 30, 60]
  if (!keyframeOptions.includes(keyframeInterval)) {
    keyframeOptions.push(keyframeInterval)
    keyframeOptions.sort((a, b) => a - b)
  }

  return (
    <div className="space-y-3 border-t border-line-soft pt-4">
      <div className="text-[11px] leading-relaxed text-muted">
        {local ? t('settings.av1HostHint') : t('settings.av1RemoteHint')}
      </div>
      <div className="space-y-2">
        <div className="flex items-center gap-2 text-[12px] font-medium text-ink">
          <Cpu size={14} className="text-accent" />
          {t('settings.codecPreference')}
        </div>
        <p className="text-[11px] leading-relaxed text-muted">
          {t('settings.codecPreferenceHint')}
        </p>
        <select
          value={codecPreference}
          onChange={(event) => setCodecPreference(event.target.value)}
          className="field"
        >
          <option value="auto">{t('settings.codecAuto')}</option>
          <option value="av1">AV1</option>
          <option value="h264">H.264</option>
          <option value="vp9">VP9</option>
          <option value="vp8">VP8</option>
        </select>
        {codecExplicit ? (
          <p className="text-[10px] leading-relaxed text-muted">
            {t('settings.codecForces420')}
          </p>
        ) : null}
        {codecExplicit && !codecHostAvailable ? (
          <p className="text-[10px] leading-relaxed text-danger">
            {t('settings.codecUnavailable')}
          </p>
        ) : null}
      </div>

      <div className="space-y-2">
        <div className="flex items-center gap-2 text-[12px] font-medium text-ink">
          <Timer size={14} className="text-accent" />
          {t('settings.keyframeInterval')}
        </div>
        <select
          value={keyframeInterval}
          onChange={(event) =>
            setKeyframeInterval(Number(event.target.value))
          }
          className="field"
        >
          {keyframeOptions.map((seconds) => (
            <option key={seconds} value={seconds}>
              {seconds === 0
                ? t('settings.keyframeOff')
                : t('settings.secondsValue', { count: seconds })}
            </option>
          ))}
        </select>
        <p className="text-[11px] leading-relaxed text-muted">
          {t('settings.keyframeIntervalHint')}
        </p>
      </div>
      <label className="block">
        <span className="mb-1 block text-[12px] font-medium text-ink">
          {t('settings.videoMode')}
        </span>
        <p className="mb-1 text-[11px] leading-relaxed text-muted">
          {t('settings.videoModeHint')}
        </p>
        <select
          value={videoMode}
          onChange={(event) =>
            setVideoMode(normalizeVideoMode(event.target.value))
          }
          className="field"
        >
          {VIDEO_MODE_OPTIONS.map((mode) => (
            <option key={mode} value={mode}>
              {t(`settings.videoMode${mode[0].toUpperCase()}${mode.slice(1)}`)}
            </option>
          ))}
        </select>
      </label>

      <label className="block">
        <span className="mb-1 block text-[10px] uppercase tracking-[0.14em] text-muted">
          {t('settings.av1Device')}
        </span>
        <select
          value={device}
          onChange={(event) => setDevice(event.target.value)}
          className="field"
          disabled={!data.available}
        >
          <option value="auto">{t('settings.av1DeviceAuto')}</option>
          {data.devices.map((item) => (
            <option key={item.id} value={item.id} disabled={!item.available}>
              {item.name}
              {item.hardware ? ` · ${t('settings.av1Gpu')}` : ''}
            </option>
          ))}
          {device !== 'auto' &&
          !data.devices.some((item) => item.id === device) ? (
            <option value={device}>{device}</option>
          ) : null}
        </select>
      </label>
      <p className="text-[11px] leading-relaxed text-muted">
        {!data.available
          ? t('settings.av1BuildMissing')
          : data.devices.length <= 1
            ? t('settings.av1DeviceCpuOnly')
            : t('settings.av1DeviceHint')}
      </p>

      <label className="block">
        <span className="mb-1 block text-[10px] uppercase tracking-[0.14em] text-muted">
          {t('settings.av1Speed')}
        </span>
        <select
          value={speed}
          onChange={(event) =>
            setSpeed(event.target.value as Av1Settings['speed'])
          }
          className="field"
          disabled={!data.available}
        >
          {AV1_SPEEDS.map((item) => (
            <option key={item.value} value={item.value}>
              {t(item.label)}
            </option>
          ))}
        </select>
      </label>
      <p className="text-[11px] leading-relaxed text-muted">
        {t('settings.av1SpeedHint')}
      </p>

      <div className="flex items-center justify-between gap-4">
        <div>
          <div className="text-[12px] font-medium text-ink">
            {t('settings.av1AutoParams')}
          </div>
          <div className="mt-1 text-[11px] leading-relaxed text-muted">
            {t('settings.av1AutoParamsHint')}
          </div>
        </div>
        <Toggle
          checked={autoParams}
          onChange={setAutoParams}
          label={t('settings.av1AutoParams')}
        />
      </div>

      {!autoParams ? (
        <div className="space-y-3">
          <label className="block">
            <span className="flex items-center justify-between text-[11px] text-ink">
              <span>{t('settings.av1Qp')}</span>
              <span className="font-mono text-accent">{qp}</span>
            </span>
            <input
              type="range"
              min={1}
              max={63}
              value={qp}
              onChange={(event) => setQp(Number(event.target.value))}
              className="mt-1 w-full"
            />
            <span className="text-[10px] leading-relaxed text-muted">
              {t('settings.av1QpHint')}
            </span>
          </label>
          <label className="hidden">
            <span className="flex items-center justify-between text-[11px] text-ink">
              <span>{t('settings.av1MaxArea')}</span>
              <span className="font-mono text-accent">{maxArea}%</span>
            </span>
            <input
              type="range"
              min={5}
              max={100}
              step={5}
              value={maxArea}
              onChange={(event) => setMaxArea(Number(event.target.value))}
              className="mt-1 w-full"
            />
            <span className="text-[10px] leading-relaxed text-muted">
              {t('settings.av1MaxAreaHint')}
            </span>
          </label>
          <label className="block">
            <span className="flex items-center justify-between text-[11px] text-ink">
              <span>{t('settings.av1Threads')}</span>
              <span className="font-mono text-accent">{threads}</span>
            </span>
            <input
              type="range"
              min={1}
              max={32}
              value={threads}
              onChange={(event) => setThreads(Number(event.target.value))}
              className="mt-1 w-full"
            />
            <span className="text-[10px] leading-relaxed text-muted">
              {t('settings.av1ThreadsHint')}
            </span>
          </label>
        </div>
      ) : null}

      {data.effective ? (
        <p className="rounded-lg bg-panel/60 px-3 py-2 text-[11px] leading-relaxed text-muted">
          {data.effective.hardware
            ? t('settings.av1EffectiveGpu', {
                quality: data.active_quality
                  ? t(
                      QUALITY_LABEL_KEYS[data.active_quality] ??
                        'session.qualityBalanced',
                    )
                  : '—',
                preset: data.effective.enc_mode,
                qp: data.effective.qp,
                area: data.effective.max_area_percent,
              })
            : t('settings.av1Effective', {
                quality: data.active_quality
                  ? t(
                      QUALITY_LABEL_KEYS[data.active_quality] ??
                        'session.qualityBalanced',
                    )
                  : '—',
                qp: data.effective.qp,
                area: data.effective.max_area_percent,
                mode: data.effective.enc_mode,
                threads: data.effective.threads,
              })}
        </p>
      ) : null}

      <div className="flex items-center gap-2">
        <button
          type="button"
          className="btn btn-primary h-8 px-3 text-[11px]"
          disabled={busy}
          onClick={() => void save()}
        >
          <Check size={12} />
          {t('settings.av1Save')}
        </button>
        {note === 'saved' ? (
          <span className="text-[11px] text-accent">{t('settings.av1Saved')}</span>
        ) : note === 'failed' ? (
          <span className="text-[11px] text-warn">{t('error.settings_failed')}</span>
        ) : null}
      </div>
    </div>
  )
}

export function PreferencesControls({
  section = 'all',
}: {
  section?: 'general' | 'display' | 'network' | 'service' | 'all'
}) {
  const { t, i18n } = useTranslation()
  const theme = useAppStore((state) => state.theme)
  const setTheme = useAppStore((state) => state.setTheme)
  const quality = useAppStore((state) => state.qualityWatermark)
  const setQuality = useAppStore((state) => state.setQualityWatermark)
  const watermarkFade = useAppStore((state) => state.watermarkFade)
  const setWatermarkFade = useAppStore((state) => state.setWatermarkFade)
  const autoAudio = useAppStore((state) => state.autoAudio)
  const setAutoAudio = useAppStore((state) => state.setAutoAudio)
  const newConnectionMode = useAppStore((state) => state.newConnectionMode)
  const setNewConnectionMode = useAppStore(
    (state) => state.setNewConnectionMode,
  )
  const remoteClipboardFiles = useAppStore(
    (state) => state.remoteClipboardFiles,
  )
  const setRemoteClipboardFiles = useAppStore(
    (state) => state.setRemoteClipboardFiles,
  )
  const clipboardVirtualFiles = useAppStore(
    (state) => state.clipboardVirtualFiles,
  )
  const setClipboardVirtualFiles = useAppStore(
    (state) => state.setClipboardVirtualFiles,
  )
  const rememberDevice = useAppStore((state) => state.rememberDevice)
  const setRememberDevice = useAppStore((state) => state.setRememberDevice)
  const keyboardGrab = useAppStore((state) => state.keyboardGrab)
  const setKeyboardGrab = useAppStore((state) => state.setKeyboardGrab)
  const localIme = useAppStore((state) => state.localIme)
  const setLocalIme = useAppStore((state) => state.setLocalIme)
  const askOnCloseMultiple = useAppStore((state) => state.askOnCloseMultiple)
  const setAskOnCloseMultiple = useAppStore(
    (state) => state.setAskOnCloseMultiple,
  )
  const comboForwardAsked = useAppStore((state) => state.comboForwardAsked)
  const grabApplicable = keyboardGrabApplicable()
  const [grabAvailable, setGrabAvailable] = useState(() =>
    keyboardGrabAvailable(),
  )
  const localMode = useAppStore((state) => state.localMode)
  const security = useAppStore((state) => state.security)
  const saveSecurity = useAppStore((state) => state.saveSecurity)
  const defaultPreset = useAppStore((state) => state.defaultPreset)
  const setDefaultPreset = useAppStore((state) => state.setDefaultPreset)
  const advancedQuality = useAppStore((state) => state.advancedQuality)
  const setAdvancedQuality = useAppStore(
    (state) => state.setAdvancedQuality,
  )
  const lockTimeout = useAppStore((state) => state.lockTimeout)
  const setLockTimeout = useAppStore((state) => state.setLockTimeout)
  const server = useAppStore((state) => state.server)
  const token = useAppStore((state) => state.token)
  const setNetworkPorts = useAppStore((state) => state.setNetworkPorts)
  const language = i18n.language.startsWith('zh') ? 'zh-CN' : 'en'
  const showGeneral = section === 'general' || section === 'all'
  const showDisplay = section === 'display' || section === 'all'
  const showNetwork = section === 'network' || section === 'all'
  const showService = section === 'service' || section === 'all'

  // The shell injects its X11/Wayland verdict after the page loads; refresh
  // whenever it (re)publishes it.
  useEffect(() => {
    if (!grabApplicable) return
    const refresh = () => setGrabAvailable(keyboardGrabAvailable())
    refresh()
    return subscribeKeyboardGrab(refresh)
  }, [grabApplicable])

  return (
    <div className="space-y-5">
      {showGeneral ? (
        <>
          <div className="space-y-2">
            <div className="flex items-center gap-2 text-[12px] font-medium text-ink">
              <Sun size={14} className="text-accent" />
              {t('settings.theme')}
            </div>
            <Segment<Theme>
              value={theme}
              onChange={setTheme}
              options={[
                {
                  value: 'light',
                  label: t('settings.themeLight'),
                  icon: <Sun size={13} />,
                },
                {
                  value: 'dark',
                  label: t('settings.themeDark'),
                  icon: <Moon size={13} />,
                },
              ]}
            />
          </div>

          <div className="space-y-2">
            <div className="flex items-center gap-2 text-[12px] font-medium text-ink">
              <Timer size={14} className="text-accent" />
              {t('settings.autoLock')}
            </div>
            <p className="text-[11px] leading-relaxed text-muted">
              {t('settings.autoLockHint')}
            </p>
            <select
              value={lockTimeout}
              onChange={(event) =>
                void setLockTimeout(Number(event.target.value))
              }
              className="field"
            >
              {(lockTimeout === 0 ||
              [30, 60, 120, 300, 900].includes(lockTimeout)
                ? [30, 60, 120, 300, 900, 0]
                : [30, 60, 120, 300, 900, lockTimeout, 0]
              ).map((seconds) => (
                <option key={seconds} value={seconds}>
                  {seconds === 0
                    ? t('settings.never')
                    : seconds < 60
                      ? t('settings.secondsValue', { count: seconds })
                      : t('settings.minutesValue', {
                          count: Math.round(seconds / 60),
                        })}
                </option>
              ))}
            </select>
          </div>

          <div className="flex items-center justify-between gap-4">
            <div>
              <div className="flex items-center gap-2 text-[12px] font-medium text-ink">
                <LayoutGrid size={14} className="text-accent" />
                {t('settings.newConnectionWindow')}
              </div>
              <div className="mt-1 text-[11px] leading-relaxed text-muted">
                {t('settings.newConnectionWindowHint')}
              </div>
            </div>
            <Toggle
              checked={newConnectionMode !== 'tab'}
              onChange={(enabled) =>
                setNewConnectionMode(enabled ? 'sessions' : 'tab')
              }
              label={t('settings.newConnectionWindow')}
            />
          </div>

          <div className="flex items-center justify-between gap-4">
            <div>
              <div className="flex items-center gap-2 text-[12px] font-medium text-ink">
                <X size={14} className="text-accent" />
                {t('settings.askOnCloseMultiple')}
              </div>
              <div className="mt-1 text-[11px] leading-relaxed text-muted">
                {t('settings.askOnCloseMultipleHint')}
              </div>
            </div>
            <Toggle
              checked={askOnCloseMultiple}
              onChange={setAskOnCloseMultiple}
              label={t('settings.askOnCloseMultiple')}
            />
          </div>

          <div className="space-y-2">
            <div className="flex items-center gap-2 text-[12px] font-medium text-ink">
              <Languages size={14} className="text-accent" />
              {t('settings.language')}
            </div>
            <Segment<string>
              value={language}
              onChange={(value) => setLanguage(value)}
              options={[
                { value: 'en', label: 'English' },
                { value: 'zh-CN', label: '中文' },
              ]}
            />
          </div>

          {grabApplicable ? (
            <div className="flex items-center justify-between gap-4">
              <div>
                <div className="flex items-center gap-2 text-[12px] font-medium text-ink">
                  <KeyRound size={14} className="text-accent" />
                  {t('settings.keyboardGrab')}
                </div>
                <div className="mt-1 text-[11px] leading-relaxed text-muted">
                  {grabAvailable
                    ? t('settings.keyboardGrabHint')
                    : t('settings.keyboardGrabUnsupported')}
                </div>
                {comboForwardAsked ? (
                  <div className="mt-1 text-[10px] leading-relaxed text-muted">
                    {t(
                      comboForwardAsked === 'enabled'
                        ? 'settings.comboForwardRememberedOn'
                        : 'settings.comboForwardRememberedOff',
                    )}
                  </div>
                ) : null}
              </div>
              <Toggle
                checked={keyboardGrab && grabAvailable}
                disabled={!grabAvailable}
                onChange={setKeyboardGrab}
                label={t('settings.keyboardGrab')}
              />
            </div>
          ) : null}

          <div className="flex items-center justify-between gap-4">
            <div>
              <div className="flex items-center gap-2 text-[12px] font-medium text-ink">
                <Keyboard size={14} className="text-accent" />
                {t('settings.localIme')}
              </div>
              <div className="mt-1 text-[11px] leading-relaxed text-muted">
                {t('settings.localImeHint')}
              </div>
            </div>
            <Toggle
              checked={localIme}
              onChange={setLocalIme}
              label={t('settings.localIme')}
            />
          </div>

          {/* The storage root is a host setting. The /api/settings route
              answers the remote session too, and the core validates the path
              on the host before saving, so a remote browser edits the host's
              receive folder exactly as the host's own page does. */}
          {security ? <StorageControls security={security} /> : null}
        </>
      ) : null}

      {showDisplay ? (
        <>
          <div className="flex items-center justify-between gap-4">
            <div>
              <div className="flex items-center gap-2 text-[12px] font-medium text-ink">
                <Waves size={14} className="text-accent" />
                {t('settings.watermark')}
              </div>
              <div className="mt-1 text-[11px] leading-relaxed text-muted">
                {t('settings.watermarkHint')}
              </div>
            </div>
            <Toggle
              checked={quality}
              onChange={setQuality}
              label={t('settings.watermark')}
            />
          </div>

          <div className="flex items-center justify-between gap-4">
            <div>
              <div className="flex items-center gap-2 text-[12px] font-medium text-ink">
                <MousePointer2 size={14} className="text-accent" />
                {t('settings.showRemoteCursor')}
                {restartRequiredKeys(security).includes('show_remote_cursor') ? (
                  <span className="rounded border border-warn/40 bg-warn/10 px-1 py-0.5 text-[9px] leading-none text-warn">
                    {t('settings.restartRequired')}
                  </span>
                ) : null}
              </div>
              <div className="mt-1 text-[11px] leading-relaxed text-muted">
                {t('settings.showRemoteCursorHint')}
              </div>
            </div>
            <Toggle
              checked={security?.show_remote_cursor === true}
              onChange={(enabled) =>
                void saveSecurity({ showRemoteCursor: enabled })
              }
              label={t('settings.showRemoteCursor')}
            />
          </div>

          <div className="flex items-center justify-between gap-4">
            <div>
              <div className="flex items-center gap-2 text-[12px] font-medium text-ink">
                <Focus size={14} className="text-accent" />
                {t('settings.watermarkFade')}
              </div>
              <div className="mt-1 text-[11px] leading-relaxed text-muted">
                {t('settings.watermarkFadeHint')}
              </div>
            </div>
            <Toggle
              checked={watermarkFade}
              onChange={setWatermarkFade}
              label={t('settings.watermarkFade')}
            />
          </div>

          <div className="flex items-center justify-between gap-4">
            <div>
              <div className="flex items-center gap-2 text-[12px] font-medium text-ink">
                <Gauge size={14} className="text-accent" />
                {t('settings.advancedQuality')}
              </div>
              <div className="mt-1 text-[11px] leading-relaxed text-muted">
                {t('settings.advancedQualityHint')}
              </div>
            </div>
            <Toggle
              checked={advancedQuality}
              onChange={setAdvancedQuality}
              label={t('settings.advancedQuality')}
            />
          </div>

          <div className="flex items-center justify-between gap-4">
            <div>
              <div className="flex items-center gap-2 text-[12px] font-medium text-ink">
                <Volume2 size={14} className="text-accent" />
                {t('settings.autoAudio')}
              </div>
              <div className="mt-1 text-[11px] leading-relaxed text-muted">
                {t('settings.autoAudioHint')}
              </div>
            </div>
            <Toggle
              checked={autoAudio}
              onChange={setAutoAudio}
              label={t('settings.autoAudio')}
            />
          </div>

          <div className="flex items-center justify-between gap-4">
            <div>
              <div className="flex items-center gap-2 text-[12px] font-medium text-ink">
                <KeyRound size={14} className="text-accent" />
                {t('settings.rememberDevice')}
              </div>
              <div className="mt-1 text-[11px] leading-relaxed text-muted">
                {t('settings.rememberDeviceHint')}
              </div>
            </div>
            <Toggle
              checked={rememberDevice}
              onChange={setRememberDevice}
              label={t('settings.rememberDevice')}
            />
          </div>

          {localMode ? (
            <>
              <div className="flex items-center justify-between gap-4">
                <div>
                  <div className="flex items-center gap-2 text-[12px] font-medium text-ink">
                    <ClipboardCopy size={14} className="text-accent" />
                    {t('settings.remoteClipboardFiles')}
                  </div>
                  <div className="mt-1 text-[11px] leading-relaxed text-muted">
                    {t('settings.remoteClipboardFilesHint')}
                  </div>
                </div>
                <Toggle
                  checked={remoteClipboardFiles}
                  onChange={setRemoteClipboardFiles}
                  label={t('settings.remoteClipboardFiles')}
                />
              </div>
              <div className="flex items-center justify-between gap-4">
                <div>
                  <div className="flex items-center gap-2 text-[12px] font-medium text-ink">
                    <ClipboardCopy size={14} className="text-accent" />
                    {t('settings.clipboardVirtualFiles')}
                  </div>
                  <div className="mt-1 text-[11px] leading-relaxed text-muted">
                    {t('settings.clipboardVirtualFilesHint')}
                  </div>
                </div>
                <Toggle
                  checked={clipboardVirtualFiles}
                  onChange={setClipboardVirtualFiles}
                  label={t('settings.clipboardVirtualFiles')}
                />
              </div>
            </>
          ) : null}

          <div className="space-y-2">
            <div className="flex items-center gap-2 text-[12px] font-medium text-ink">
              <Gauge size={14} className="text-accent" />
              {t('settings.defaultPreset')}
            </div>
            <p className="text-[11px] leading-relaxed text-muted">
              {t('settings.defaultPresetHint')}
            </p>
            <p className="rounded-md border border-line bg-panel/40 px-2.5 py-1.5 text-[10px] leading-relaxed text-muted">
              {t('settings.viewerOnly')}
            </p>
            <div className="space-y-1.5" role="radiogroup">
              {QUALITY_PRESETS.map((preset) => {
                const selected = defaultPreset === preset.value
                return (
                  <button
                    key={preset.value}
                    type="button"
                    role="radio"
                    aria-checked={selected}
                    onClick={() => setDefaultPreset(preset.value)}
                    className={
                      'flex w-full items-start gap-2 rounded-lg border px-3 py-2 text-left transition ' +
                      (selected
                        ? 'border-accent/40 bg-accent-soft/60'
                        : 'border-line bg-panel/40 hover:border-line hover:bg-panel')
                    }
                  >
                    <span
                      className={
                        'mt-0.5 grid h-4 w-4 shrink-0 place-items-center rounded-full border ' +
                        (selected
                          ? 'border-accent bg-accent text-white'
                          : 'border-line text-transparent')
                      }
                    >
                      <Check size={10} />
                    </span>
                    <span className="min-w-0">
                      <span
                        className={
                          'block text-[12px] font-medium ' +
                          (selected ? 'text-accent' : 'text-ink')
                        }
                      >
                        {t(preset.label)}
                      </span>
                      <span className="mt-0.5 block text-[11px] leading-relaxed text-muted">
                        {t(preset.description)}
                      </span>
                    </span>
                  </button>
                )
              })}
            </div>
          </div>

          {token ? (
            <Av1Controls token={token} local={localMode} />
          ) : null}
        </>
      ) : null}

      {showNetwork && security ? (
        <NetworkFamilyControls
          security={security}
          onSave={saveSecurity}
        />
      ) : null}

      {showNetwork && server ? (
        <NetworkPortSettings
          key={`${server.tcp_port}:${server.udp_port}`}
          server={server}
          onSave={setNetworkPorts}
        />
      ) : null}

      {showService ? (
        <>
          <ServicePanel token={token} showUnavailable local={localMode} />
          {server?.local ? <WindowsSessionsPanel token={token} /> : null}
        </>
      ) : null}
    </div>
  )
}
