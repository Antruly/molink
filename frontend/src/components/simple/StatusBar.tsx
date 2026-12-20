import { useCallback, useEffect, useState } from 'react'
import { useTranslation } from 'react-i18next'
import { fetchHostStats, type HostStats } from '../../lib/api'
import { useAppStore } from '../../store/app'

function memory(bytes: number): string {
  if (!Number.isFinite(bytes) || bytes <= 0) return '—'
  const mib = bytes / (1024 * 1024)
  return mib >= 1024 ? `${(mib / 1024).toFixed(1)} GiB` : `${mib.toFixed(0)} MiB`
}

/// One-line footer: server state, capture/input backends, memory/CPU, the
/// saved-device count and the version. Kept 24px tall on purpose.
export function StatusBar() {
  const { t } = useTranslation()
  const server = useAppStore((state) => state.server)
  const device = useAppStore((state) => state.device)
  const token = useAppStore((state) => state.token)
  const localMode = useAppStore((state) => state.localMode)
  const savedDevices = useAppStore((state) => state.savedDevices)
  const [stats, setStats] = useState<HostStats | null>(null)

  const load = useCallback(async () => {
    if (!token || !localMode) return
    try {
      setStats(await fetchHostStats(token))
    } catch {
      // Hosts without /api/stats simply show dashes for memory/CPU.
    }
  }, [token, localMode])

  useEffect(() => {
    const initial = window.setTimeout(() => void load(), 0)
    const timer = window.setInterval(() => void load(), 4000)
    return () => {
      window.clearTimeout(initial)
      window.clearInterval(timer)
    }
  }, [load])

  const info = server?.server
  const version = server?.version ?? device?.version ?? ''
  const enabled = info?.enabled ?? true
  const online = info?.online ?? false
  const registered = info?.registered ?? false
  const dot = !enabled
    ? 'bg-muted'
    : online
      ? 'bg-accent'
      : registered
        ? 'bg-warn'
        : 'bg-danger'
  const serverText = !enabled
    ? t('simple.lanOnly')
    : online
      ? t('simple.statusServerOnline')
      : registered
        ? t('simple.statusServerConnecting')
        : t('simple.statusServerOffline')
  const captureBackend = stats?.capture?.backend || server?.capture?.backend || '—'
  const inputBackend = stats?.input?.backend || server?.input?.backend || '—'
  const mem = stats ? memory(stats.totals.rss_bytes) : '—'
  const cpu =
    stats && stats.totals.cpu_measured
      ? `${stats.totals.cpu_percent.toFixed(0)}%`
      : '—'

  return (
    <footer className="mt-3 flex h-6 items-center gap-x-4 overflow-hidden border-t border-line-soft px-1 text-[10px] text-muted">
      <span className="flex shrink-0 items-center gap-1.5">
        <span className={`h-1.5 w-1.5 rounded-full ${dot}`} />
        {serverText}
      </span>
      <span className="hidden min-w-0 truncate sm:inline">
        {t('stats.capture')}：{captureBackend} · {t('stats.inputBackend')}：{inputBackend}
      </span>
      <span className="hidden shrink-0 md:inline">
        {t('stats.memory')}：{mem} · {t('stats.cpu')}：{cpu}
      </span>
      <span className="hidden shrink-0 lg:inline">
        {t('simple.savedCount', { count: savedDevices.length })}
      </span>
      <span className="ml-auto shrink-0 font-mono">{version || '—'}</span>
    </footer>
  )
}
