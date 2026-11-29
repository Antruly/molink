import {
  AlertCircle,
  ArrowUpRight,
  Check,
  Download,
  Code2,
  Globe,
  Loader2,
  RefreshCw,
  ShieldCheck,
  Star,
} from 'lucide-react'
import { useEffect, useMemo, useState } from 'react'
import { useTranslation } from 'react-i18next'
import { openExternal } from '../lib/shell'
import {
  applyCoreUpdate,
  checkCoreUpdate,
  coreBaseUrl,
  fetchUpdateState,
  type UpdateState,
} from '../lib/api'
import { isNewer } from '../lib/update'
import { useAppStore } from '../store/app'
import { Logo } from './Logo'

const REPOSITORY = 'https://github.com/Antruly/molink'
const WEBSITE = 'https://ssrv.top/molink'
const REPO_API = 'https://api.github.com/repos/Antruly/molink'
const RELEASE_API =
  'https://api.github.com/repos/Antruly/molink/releases/latest'
const RELEASES = 'https://github.com/Antruly/molink/releases/latest'

type CheckState = 'idle' | 'checking' | 'latest' | 'update' | 'error'

const TRANSIENT = new Set(['checking', 'downloading', 'verifying', 'installing'])

function formatSize(bytes: number): string {
  if (!bytes || bytes <= 0) return ''
  const mb = bytes / (1024 * 1024)
  if (mb >= 100) return `${Math.round(mb)} MB`
  if (mb >= 1) return `${mb.toFixed(1)} MB`
  return `${Math.max(1, Math.round(bytes / 1024))} KB`
}

function isTransient(state: UpdateState | null): boolean {
  return state !== null && TRANSIENT.has(state.phase)
}

export function AboutPanel() {
  const { t } = useTranslation()
  const version = useAppStore(
    (state) => state.server?.version ?? state.device?.version ?? '—',
  )
  const token = useAppStore((state) => state.token)
  const localMode = useAppStore((state) => state.localMode)
  const [stars, setStars] = useState<number | null>(null)
  const [check, setCheck] = useState<CheckState>('idle')
  const [remoteLatest, setRemoteLatest] = useState<{
    version: string
    url: string
  } | null>(null)
  const [update, setUpdate] = useState<UpdateState | null>(null)

  // Stars are cosmetic: a blocked network or an API rate limit must leave the
  // page fully usable.
  useEffect(() => {
    let alive = true
    fetch(REPO_API, { headers: { Accept: 'application/vnd.github+json' } })
      .then((response) => (response.ok ? response.json() : null))
      .then((data) => {
        if (alive && data && typeof data.stargazers_count === 'number') {
          setStars(data.stargazers_count)
        }
      })
      .catch(() => {})
    return () => {
      alive = false
    }
  }, [])

  // The core runs the check, download and install. It returns immediately, so
  // this effect is the poll loop that follows the worker's state machine.
  useEffect(() => {
    if (!isTransient(update) || !token) return
    let cancelled = false
    const timer = window.setTimeout(() => {
      fetchUpdateState(token)
        .then((next) => {
          if (!cancelled) setUpdate(next)
        })
        .catch(() => {
          // A transient poll failure is retried by the next tick; a real
          // failure comes back in the state instead.
          if (!cancelled) setUpdate((current) => current)
        })
    }, 400)
    return () => {
      cancelled = true
      window.clearTimeout(timer)
    }
  }, [update, token])

  // Push channel for the same state machine. Polling is still the fallback
  // (and what drives progress when the socket is unavailable).
  useEffect(() => {
    if (!localMode || !token) return
    const base = coreBaseUrl().replace(/^http/, 'ws')
    let socket: WebSocket | null = null
    try {
      socket = new WebSocket(
        `${base}/ws/update?token=${encodeURIComponent(token)}`,
      )
    } catch {
      return
    }
    socket.onmessage = (event) => {
      try {
        const payload = JSON.parse(String(event.data)) as UpdateState & {
          type?: string
        }
        if (payload?.type === 'update') setUpdate(payload)
      } catch {
        // A malformed frame must not break the polled path.
      }
    }
    return () => {
      socket?.close()
    }
  }, [localMode, token])

  // Without the core updater (a remote host's page, or an older build) keep
  // the original "open the release page" behaviour.
  const checkRemote = async () => {
    setCheck('checking')
    setRemoteLatest(null)
    try {
      const response = await fetch(RELEASE_API, {
        headers: { Accept: 'application/vnd.github+json' },
      })
      if (!response.ok) {
        setCheck('error')
        return
      }
      const release = (await response.json()) as {
        tag_name?: string
        html_url?: string
      }
      const tag = (release.tag_name ?? '').replace(/^v/i, '')
      if (!tag) {
        setCheck('error')
        return
      }
      if (isNewer(tag, version)) {
        setRemoteLatest({
          version: tag,
          url: release.html_url ?? REPOSITORY,
        })
        setCheck('update')
      } else {
        setCheck('latest')
      }
    } catch {
      setCheck('error')
    }
  }

  const checkLocal = async () => {
    if (!token) return
    setCheck('checking')
    try {
      const initial = await checkCoreUpdate(token)
      setUpdate(initial)
      if (initial.phase === 'error') setCheck('error')
    } catch {
      setUpdate(null)
      setCheck('error')
    }
  }

  const install = async () => {
    if (!token) return
    try {
      const initial = await applyCoreUpdate(
        token,
        update?.asset_index ?? -1,
        true,
      )
      setUpdate(initial)
    } catch {
      setUpdate(null)
      setCheck('error')
    }
  }

  const phase = update?.phase
  const busy = isTransient(update)
  const available = Boolean(update?.update_available)
  const privilege = phase === 'needs_privilege'
  const finished = phase === 'done' || phase === 'needs_restart'
  const updateError =
    phase === 'error' || privilege || (!update && check === 'error')
  // The core state is authoritative once a request has been made; `check`
  // only covers the window before the first state arrives and the remote
  // (non-local) flow.
  const effectiveCheck: CheckState = update
    ? phase === 'checking'
      ? 'checking'
      : phase === 'error'
        ? 'error'
        : update.update_available
          ? 'update'
          : 'latest'
    : check

  const size = useMemo(
    () => formatSize(update?.asset?.size ?? update?.total_bytes ?? 0),
    [update],
  )

  const errorText = (() => {
    if (!updateError) return ''
    if (!update) {
      return t('settings.aboutUpdateErrorNetwork')
    }
    switch (update.error_code) {
      case 'network':
        return t('settings.aboutUpdateErrorNetwork')
      case 'checksum':
        return t('settings.aboutUpdateErrorChecksum')
      case 'privilege':
        return t('settings.aboutUpdateNeedsPrivilege')
      case 'no_asset':
      case 'unsupported':
        return t('settings.aboutUpdateUnsupported')
      case 'busy':
        return t('settings.aboutUpdateBusy')
      case 'download':
      case 'install':
        return t('settings.aboutUpdateErrorInstall', {
          message: update.message || update.error_code,
        })
      default:
        return t('settings.aboutUpdateFailed')
    }
  })()

  const statusText = (() => {
    if (busy) {
      if (phase === 'checking') return t('settings.aboutChecking')
      if (phase === 'downloading') {
        const percent = Math.round((update?.progress ?? 0) * 100)
        return t('settings.aboutUpdateDownloading', {
          version: update?.latest ?? '',
          percent,
        })
      }
      if (phase === 'verifying') return t('settings.aboutUpdateVerifying')
      return t('settings.aboutUpdateInstalling')
    }
    if (phase === 'done') return t('settings.aboutUpdateRestarting')
    if (phase === 'needs_restart') return t('settings.aboutUpdateNeedsRestart')
    if (updateError) return errorText
    if (available) {
      return size
        ? t('settings.aboutUpdateWithSize', {
            version: update?.latest ?? '',
            size,
          })
        : t('settings.aboutUpdate', { version: update?.latest ?? '' })
    }
    if (phase === 'idle' && update?.latest) {
      return t('settings.aboutLatest')
    }
    if (!localMode) {
      return check === 'checking'
        ? t('settings.aboutChecking')
        : check === 'latest'
          ? t('settings.aboutLatest')
          : check === 'update' && remoteLatest
            ? t('settings.aboutUpdate', { version: remoteLatest.version })
            : check === 'error'
              ? t('settings.aboutUpdateFailed')
              : t('settings.aboutCurrent', { version })
    }
    return t('settings.aboutCurrent', { version })
  })()

  const canInstall = localMode && available && !busy && !finished && !privilege
  const canRetry =
    localMode && (privilege || (updateError && available)) && Boolean(token)
  const canCheck = !busy

  const row =
    'flex items-center justify-between gap-3 rounded-lg border border-line bg-panel/50 px-3 py-2.5'
  const link =
    'inline-flex items-center gap-1.5 text-[12px] font-medium text-accent transition hover:underline'

  return (
    <div className="space-y-5">
      <div className="flex items-center gap-3">
        <Logo size={40} />
        <div className="min-w-0">
          <div className="text-[16px] font-semibold text-ink">moLink</div>
          <div className="text-[11px] text-muted">
            {t('app.tagline')} · v{version}
          </div>
        </div>
        <button
          type="button"
          onClick={() => openExternal(REPOSITORY)}
          className="ml-auto inline-flex shrink-0 items-center gap-1.5 rounded-full border border-line bg-panel px-3 py-1.5 text-[11px] font-medium text-ink transition hover:border-accent/40 hover:text-accent"
        >
          <Star size={13} />
          {stars === null ? t('settings.aboutStarsUnknown') : stars}
        </button>
      </div>

      <div className="space-y-2">
        <div className={row}>
          <span className="flex items-center gap-2 text-[12px] text-muted">
            <Code2 size={14} />
            {t('settings.aboutRepository')}
          </span>
          <button
            type="button"
            onClick={() => openExternal(REPOSITORY)}
            className={link}
          >
            {t('settings.aboutOpen')}
            <ArrowUpRight size={12} />
          </button>
        </div>
        <div className={row}>
          <span className="flex items-center gap-2 text-[12px] text-muted">
            <Globe size={14} />
            {t('settings.aboutWebsite')}
          </span>
          <button
            type="button"
            onClick={() => openExternal(WEBSITE)}
            className={link}
          >
            ssvr.top/molink
            <ArrowUpRight size={12} />
          </button>
        </div>
        <div className={row}>
          <span className="flex items-center gap-2 text-[12px] text-muted">
            <ShieldCheck size={14} />
            {t('settings.aboutLicense')}
          </span>
          <span className="font-mono text-[11px] text-ink">MIT</span>
        </div>
      </div>

      <div className="rounded-xl border border-accent/30 bg-accent-soft/40 p-3.5">
        <div className="flex items-start gap-2">
          <Star size={15} className="mt-0.5 shrink-0 text-accent" />
          <div className="min-w-0 flex-1">
            <div className="text-[12px] font-medium text-ink">
              {t('settings.aboutStarHint')}
            </div>
            <div className="mt-1 flex flex-wrap items-center gap-2">
              <button
                type="button"
                onClick={() => openExternal(REPOSITORY)}
                className="btn btn-primary h-8 gap-1.5 px-3 text-[11px]"
              >
                <Star size={13} />
                {t('settings.aboutStar')}
              </button>
              {stars !== null ? (
                <span className="text-[11px] text-muted">
                  {t('settings.aboutStarsCount', { count: stars })}
                </span>
              ) : null}
            </div>
          </div>
        </div>
      </div>

      <div className="rounded-lg border border-line bg-panel/50 px-3 py-2.5">
        <div className="flex flex-wrap items-center gap-2">
          <div className="min-w-0 flex-1">
            <div className="text-[12px] font-medium text-ink">
              {t('settings.aboutCheckUpdate')}
            </div>
            <div
              className={`mt-0.5 text-[11px] ${
                updateError ? 'text-danger' : 'text-muted'
              }`}
            >
              {statusText}
            </div>
            {localMode && update?.asset && available ? (
              <div className="mt-1 truncate font-mono text-[10px] text-muted">
                {update.asset.name}
              </div>
            ) : null}
          </div>
          {busy ? (
            finished ? null : (
              <Loader2 size={15} className="animate-spin text-accent" />
            )
          ) : canInstall ? (
            <button
              type="button"
              onClick={() => void install()}
              className="btn btn-primary h-8 gap-1.5 px-2.5 text-[11px]"
            >
              <Download size={13} />
              {t('settings.aboutUpdateDownloadInstall')}
            </button>
          ) : canRetry ? (
            <button
              type="button"
              onClick={() => void install()}
              className="btn btn-primary h-8 gap-1.5 px-2.5 text-[11px]"
            >
              <RefreshCw size={13} />
              {t('settings.aboutUpdateRetry')}
            </button>
          ) : finished ? null : localMode ? (
            <button
              type="button"
              onClick={() => void checkLocal()}
              disabled={!canCheck}
              className="btn h-8 gap-1.5 px-2.5 text-[11px]"
            >
              {effectiveCheck === 'checking' ? (
                <Loader2 size={13} className="animate-spin" />
              ) : effectiveCheck === 'latest' ? (
                <Check size={13} className="text-emerald-500" />
              ) : (
                <RefreshCw size={13} />
              )}
              {effectiveCheck === 'checking'
                ? t('settings.aboutChecking')
                : t('settings.aboutCheckUpdate')}
            </button>
          ) : check === 'update' && remoteLatest ? (
            <button
              type="button"
              onClick={() => openExternal(remoteLatest.url)}
              className="btn btn-primary h-8 gap-1.5 px-2.5 text-[11px]"
            >
              <Download size={13} />
              {t('settings.aboutUpdateOpen')}
            </button>
          ) : (
            <button
              type="button"
              onClick={() => void checkRemote()}
              disabled={check === 'checking'}
              className="btn h-8 gap-1.5 px-2.5 text-[11px]"
            >
              {check === 'checking' ? (
                <Loader2 size={13} className="animate-spin" />
              ) : check === 'latest' ? (
                <Check size={13} className="text-emerald-500" />
              ) : (
                <RefreshCw size={13} />
              )}
              {check === 'checking'
                ? t('settings.aboutChecking')
                : t('settings.aboutCheckUpdate')}
            </button>
          )}
        </div>

        {localMode && phase === 'downloading' ? (
          <div className="mt-2 h-1.5 overflow-hidden rounded-full bg-line">
            <div
              className="h-full rounded-full bg-accent transition-[width] duration-300"
              style={{
                width:
                  update && update.progress > 0
                    ? `${Math.round(update.progress * 100)}%`
                    : '20%',
              }}
            />
          </div>
        ) : null}

        {updateError && localMode ? (
          <div className="mt-2 flex flex-wrap items-center gap-2">
            <span className="inline-flex items-center gap-1 text-[10px] text-danger">
              <AlertCircle size={11} />
              {t('settings.aboutUpdateManualHint')}
            </span>
            <button
              type="button"
              onClick={() => openExternal(RELEASES)}
              className="inline-flex items-center gap-1 text-[10px] font-medium text-accent hover:underline"
            >
              {t('settings.aboutUpdateReleasePage')}
              <ArrowUpRight size={10} />
            </button>
          </div>
        ) : null}
      </div>

      <div className="rounded-lg border border-line bg-panel/40 p-3.5">
        <div className="flex items-center gap-2 text-[12px] font-medium text-ink">
          <ShieldCheck size={14} className="text-accent" />
          {t('settings.aboutPrivacyTitle')}
        </div>
        <p className="mt-1.5 text-[11px] leading-relaxed text-muted">
          {t('settings.aboutPrivacy')}
        </p>
      </div>
    </div>
  )
}
