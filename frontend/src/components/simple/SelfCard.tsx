import { useEffect, useRef, useState } from 'react'
import {
  Check,
  Copy,
  Eye,
  EyeOff,
  Monitor,
  Pencil,
  RefreshCw,
  Server,
  ShieldCheck,
} from 'lucide-react'
import { useTranslation } from 'react-i18next'
import { publicDeviceId } from '../../lib/api'
import { deviceEndpoints } from '../../lib/device-address'
import { useAppStore } from '../../store/app'
import { Avatar, AvatarPicker } from './Avatar'

export function SelfCard({
  onControlHost,
  showControlHost = false,
}: {
  onControlHost?: () => void
  showControlHost?: boolean
}) {
  const { t } = useTranslation()
  const device = useAppStore((state) => state.device)
  const security = useAppStore((state) => state.security)
  const server = useAppStore((state) => state.server)
  const localMode = useAppStore((state) => state.localMode)
  const token = useAppStore((state) => state.token)
  const saveSecurity = useAppStore((state) => state.saveSecurity)
  const setAuthCode = useAppStore((state) => state.setAuthCode)
  const refreshDevice = useAppStore((state) => state.refreshDevice)
  const setAvatarValue = useAppStore((state) => state.setAvatarValue)
  const setSettingsOpen = useAppStore((state) => state.setSettingsOpen)

  // The name follows the core until the user starts editing; a draft keeps
  // keystrokes local without a state-syncing effect.
  const [nameDraft, setNameDraft] = useState<string | null>(null)
  const [editing, setEditing] = useState(false)
  const [codeVisible, setCodeVisible] = useState(false)
  const [copied, setCopied] = useState<string | null>(null)
  const [notice, setNotice] = useState<string | null>(null)
  const [pickerOpen, setPickerOpen] = useState(false)
  const [showAllAddresses, setShowAllAddresses] = useState(false)
  const inputRef = useRef<HTMLInputElement>(null)

  // A consumed single-use code is replaced by the core immediately. Without a
  // poll the host screen kept showing the spent code until something else
  // happened to refresh the device card, which is exactly when a viewer needs
  // to read the new one. Two loopback GETs per 1.5 s keep it under 2 s.
  useEffect(() => {
    if (!localMode || !token) return
    const timer = window.setInterval(() => void refreshDevice(), 1500)
    return () => window.clearInterval(timer)
  }, [localMode, token, refreshDevice])

  const storedName = security?.device_name ?? device?.device_name ?? ''
  const name = nameDraft ?? storedName

  if (!localMode) return null

  const serverInfo = server?.server
  const enabled = serverInfo?.enabled ?? true
  const registered = serverInfo?.registered ?? false
  const online = serverInfo?.online ?? false
  // One source for the shown/copied ID, the same helper the home and
  // settings screens use; the local identity only stands in while this host
  // has not registered yet.
  const directoryId = publicDeviceId(serverInfo)
  const localId = device?.device_id ?? ''
  const shownId = registered && directoryId ? directoryId : localId
  const endpoints = deviceEndpoints(
    device?.addresses,
    device?.port,
    window.location.hostname,
  )
  const primaryEndpoint = endpoints[0] ?? ''
  const extraEndpoints = endpoints.slice(1)
  const code = device?.code
  const avatar = device?.avatar

  const flash = (message: string) => {
    setNotice(message)
    window.setTimeout(() => setNotice(null), 2400)
  }

  const copy = async (value: string, kind: string, stripDashes = false) => {
    if (!value) return
    try {
      await navigator.clipboard.writeText(
        stripDashes ? value.replace(/-/g, '') : value,
      )
      setCopied(kind)
      window.setTimeout(() => setCopied(null), 1500)
    } catch {
      flash(t('simple.copyFailed'))
    }
  }

  const saveName = async () => {
    setEditing(false)
    const trimmed = name.trim()
    if (!security || !trimmed || trimmed === security.device_name) {
      setNameDraft(null)
      return
    }
    const saved = await saveSecurity({
      allowRemote: security.allow_remote_access,
      allowWeb: security.allow_web_client,
      discovery: security.discovery_enabled,
      allowAccessRequests: security.allow_access_requests,
      name: trimmed,
    })
    setNameDraft(null)
    if (saved) {
      flash(t('simple.nameSaved'))
      void refreshDevice()
    }
  }

  const serverLabel = !enabled
    ? t('simple.lanOnly')
    : registered && online
      ? t('simple.serverOnline')
      : registered
        ? t('simple.serverConnecting')
        : t('simple.serverOffline')

  return (
    <section className="card p-4">
      <div className="flex items-start gap-3">
        <button
          type="button"
          className="relative shrink-0 rounded-xl transition hover:scale-[1.03]"
          onClick={() => setPickerOpen(true)}
          title={t('simple.chooseAvatar')}
        >
          <Avatar value={avatar} name={name || localId} platform={device?.platform} size={44} />
          <span className="absolute -bottom-1 -right-1 grid h-4 w-4 place-items-center rounded-full border border-line bg-surface text-muted">
            <Pencil size={9} />
          </span>
        </button>
        <div className="min-w-0 flex-1">
          <div className="flex items-start justify-between gap-2">
            <div className="min-w-0">
              {editing ? (
                <input
                  ref={inputRef}
                  className="field h-8 px-2 text-[14px] font-semibold"
                  value={name}
                  autoFocus
                  maxLength={64}
                  onChange={(event) => setNameDraft(event.target.value)}
                  onBlur={() => void saveName()}
                  onKeyDown={(event) => {
                    if (event.key === 'Enter') void saveName()
                    if (event.key === 'Escape') {
                      setNameDraft(null)
                      setEditing(false)
                    }
                  }}
                />
              ) : (
                <button
                  type="button"
                  className="flex max-w-full items-center gap-1.5 text-left"
                  onClick={() => {
                    setEditing(true)
                    window.setTimeout(() => inputRef.current?.select(), 0)
                  }}
                >
                  <span className="truncate text-[15px] font-semibold text-ink">
                    {name || t('simple.unnamed')}
                  </span>
                  <Pencil size={11} className="shrink-0 text-muted" />
                </button>
              )}
              <div className="mt-1 flex flex-wrap items-center gap-1.5 text-[10px] text-muted">
                <span className="chip !px-1.5 !py-0 font-mono">{device?.platform || 'device'}</span>
                {enabled ? (
                  <span className="chip !px-1.5 !py-0 text-accent">{serverLabel}</span>
                ) : (
                  <span className="chip !px-1.5 !py-0 text-warn">{serverLabel}</span>
                )}
              </div>
            </div>
            {showControlHost && onControlHost ? (
              <button
                type="button"
                className="btn h-7 shrink-0 gap-1 !px-2 text-[10px]"
                onClick={onControlHost}
                title={t('simple.controlHostHint')}
              >
                <Monitor size={11} className="text-accent" />
                {t('simple.controlHost')}
              </button>
            ) : null}
          </div>
        </div>
      </div>

      <div className="mt-2.5 flex items-center gap-2 rounded-xl border border-line bg-panel/55 px-3 py-2">
        <span className="min-w-0 flex-1 truncate font-mono text-[21px] font-semibold tracking-wide text-ink">
          {shownId || t('simple.idPending')}
        </span>
        {shownId ? (
          <button
            type="button"
            className="grid h-7 w-7 shrink-0 place-items-center rounded-md text-muted transition hover:bg-surface hover:text-ink"
            onClick={() => void copy(shownId, 'id', true)}
            title={t('simple.copyId')}
            aria-label={t('simple.copyId')}
          >
            {copied === 'id' ? <Check size={14} className="text-accent" /> : <Copy size={14} />}
          </button>
        ) : null}
      </div>

      <div className="mt-2 rounded-xl border border-line bg-panel/55 p-2">
        <div className="flex items-center justify-between gap-2">
          <span className="flex items-center gap-1.5 text-[11px] text-muted">
            <ShieldCheck size={13} className="text-accent" />
            {t('simple.code')}
          </span>
          <div className="flex items-center gap-0.5">
            <button
              type="button"
              className="btn btn-quiet h-6 w-6 !px-0"
              onClick={() => setCodeVisible((value) => !value)}
              title={codeVisible ? t('simple.hideCode') : t('simple.showCode')}
              aria-label={codeVisible ? t('simple.hideCode') : t('simple.showCode')}
            >
              {codeVisible ? <EyeOff size={12} /> : <Eye size={12} />}
            </button>
            <button
              type="button"
              className="btn btn-quiet h-6 w-6 !px-0"
              onClick={() => void copy(code?.value ?? '', 'code')}
              title={t('simple.copyCode')}
              aria-label={t('simple.copyCode')}
              disabled={!code?.value}
            >
              {copied === 'code' ? <Check size={12} className="text-accent" /> : <Copy size={12} />}
            </button>
            <button
              type="button"
              className="btn btn-quiet h-6 w-6 !px-0"
              onClick={() => void setAuthCode(code?.mode ?? 'multi', code?.uses ?? 20)}
              title={t('simple.refreshCode')}
              aria-label={t('simple.refreshCode')}
            >
              <RefreshCw size={12} />
            </button>
          </div>
        </div>
        <div className="mt-1.5 flex items-center gap-2">
          <span className="min-w-0 flex-1 truncate font-mono text-[20px] font-semibold tracking-[.16em] text-ink">
            {codeVisible ? code?.value || '—' : '••••••'}
          </span>
          <div className="flex shrink-0 gap-0.5 rounded-full border border-line bg-surface/60 p-0.5">
            {(['single', 'multi'] as const).map((mode) => (
              <button
                key={mode}
                type="button"
                className={
                  'rounded-full px-2 py-0.5 text-[10px] transition ' +
                  (code?.mode === mode
                    ? 'bg-accent-soft text-accent'
                    : 'text-muted hover:text-ink')
                }
                onClick={() => void setAuthCode(mode, mode === 'single' ? 1 : 20)}
              >
                {mode === 'single' ? t('simple.single') : t('simple.multi')}
              </button>
            ))}
          </div>
        </div>
        <div className="mt-1 text-[10px] text-muted">
          {code ? t('simple.codeUses', { remaining: code.remaining, uses: code.uses }) : ''}
        </div>
      </div>

      {primaryEndpoint ? (
        <div className="mt-1.5">
          <div className="flex items-center gap-1 font-mono text-[10px] text-muted">
            <span className="min-w-0 truncate">{primaryEndpoint}</span>
            <button
              type="button"
              className="grid h-5 w-5 shrink-0 place-items-center rounded text-muted hover:bg-panel hover:text-ink"
              onClick={() => void copy(primaryEndpoint, 'address:0')}
              title={t('simple.copyAddress')}
              aria-label={t('simple.copyAddress')}
            >
              {copied === 'address:0' ? (
                <Check size={10} className="text-accent" />
              ) : (
                <Copy size={10} />
              )}
            </button>
            {extraEndpoints.length > 0 ? (
              <button
                type="button"
                className="shrink-0 rounded px-1 text-[10px] text-accent hover:bg-panel"
                onClick={() => setShowAllAddresses((value) => !value)}
              >
                {showAllAddresses
                  ? t('simple.hideAddresses')
                  : t('simple.moreAddresses', {
                      count: extraEndpoints.length,
                    })}
              </button>
            ) : null}
          </div>
          {showAllAddresses
            ? extraEndpoints.map((endpoint, index) => (
                <div
                  key={`${endpoint}-${index}`}
                  className="flex items-center gap-1 font-mono text-[10px] text-muted"
                >
                  <span className="min-w-0 truncate">{endpoint}</span>
                  <button
                    type="button"
                    className="grid h-5 w-5 shrink-0 place-items-center rounded text-muted hover:bg-panel hover:text-ink"
                    onClick={() => void copy(endpoint, `address:${index + 1}`)}
                    title={t('simple.copyAddress')}
                    aria-label={t('simple.copyAddress')}
                  >
                    {copied === `address:${index + 1}` ? (
                      <Check size={10} className="text-accent" />
                    ) : (
                      <Copy size={10} />
                    )}
                  </button>
                </div>
              ))
            : null}
          {endpoints.length > 1 && showAllAddresses ? (
            <div className="mt-1 text-[10px] leading-relaxed text-muted/80">
              {t('simple.multipleAddressesHint')}
            </div>
          ) : null}
        </div>
      ) : null}

      <button
        type="button"
        className="mt-2 flex w-full items-center justify-center gap-1.5 text-[10px] text-muted transition hover:text-ink"
        onClick={() => setSettingsOpen(true)}
      >
        <Server size={11} />
        {t('simple.moreSettings')}
      </button>

      {notice ? (
        <div className="mt-2 text-center text-[10px] text-accent">{notice}</div>
      ) : null}

      <AvatarPicker
        open={pickerOpen}
        value={avatar}
        name={name || localId}
        onClose={() => setPickerOpen(false)}
        onSelect={async (value) => {
          if (!token) return
          const ok = await setAvatarValue(value)
          if (ok) {
            flash(t('simple.avatarSaved'))
            void refreshDevice()
          }
        }}
      />
    </section>
  )
}
