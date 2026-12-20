import { Activity, ChevronDown, RefreshCw } from 'lucide-react'
import { useCallback, useEffect, useState } from 'react'
import { useTranslation } from 'react-i18next'
import { fetchHostStats, type HostStats } from '../../lib/api'
import { formatKbps } from '../../lib/host-stream'
import { useAppStore } from '../../store/app'

function memory(bytes: number): string {
  if (!Number.isFinite(bytes) || bytes <= 0) return '—'
  const mib = bytes / (1024 * 1024)
  return mib >= 1024 ? `${(mib / 1024).toFixed(1)} GiB` : `${mib.toFixed(0)} MiB`
}

function percent(ratio: number): string {
  if (!Number.isFinite(ratio) || ratio <= 0) return '0%'
  return `${(ratio * 100).toFixed(ratio >= 0.1 ? 0 : 1)}%`
}

function Metric({ label, value }: { label: string; value: string }) {
  return (
    <div className="flex min-w-0 items-baseline justify-between gap-2">
      <span className="truncate text-[10px] text-muted">{label}</span>
      <span className="truncate text-[11px] font-medium tabular-nums text-ink">
        {value}
      </span>
    </div>
  )
}

/// A one-line host summary that expands into the full runtime numbers.
/// Hidden when the core has no `/api/stats` endpoint or no data yet.
export function HostStatsSummary() {
  const { t } = useTranslation()
  const localMode = useAppStore((state) => state.localMode)
  const token = useAppStore((state) => state.token)
  const [stats, setStats] = useState<HostStats | null>(null)
  const [missing, setMissing] = useState(false)

  const load = useCallback(async () => {
    if (!token) return
    try {
      setStats(await fetchHostStats(token))
      setMissing(false)
    } catch {
      setMissing(true)
    }
  }, [token])

  useEffect(() => {
    if (!localMode) return
    const initial = window.setTimeout(() => void load(), 0)
    const poll = window.setInterval(() => void load(), 2000)
    return () => {
      window.clearTimeout(initial)
      window.clearInterval(poll)
    }
  }, [localMode, load])

  if (!localMode || missing || !stats) return null

  const { pipeline, totals, capture, input, display } = stats
  const backend = capture?.backend || '—'
  const viewers = stats.sessions.filter((session) => session.authenticated).length
  const fps = pipeline.measured ? pipeline.capture_fps.toFixed(0) : '—'
  const inputBackend = input?.backend || '—'

  return (
    <details className="group rounded-xl border border-line-soft bg-panel/30 px-3 py-2 text-[11px] text-muted">
      <summary className="flex cursor-pointer list-none items-center gap-2 [&::-webkit-details-marker]:hidden">
        <Activity size={12} className="shrink-0 text-accent" />
        <span className="min-w-0 flex-1 truncate text-[11px] text-ink/80">
          {t('simple.hostStatsSummary', { fps, backend, viewers })}
        </span>
        <ChevronDown
          size={13}
          className="shrink-0 transition group-open:rotate-180"
        />
      </summary>
      <div className="mt-2 border-t border-line-soft pt-2">
        <div className="grid grid-cols-1 gap-x-4 gap-y-1 sm:grid-cols-2">
          <Metric
            label={t('stats.capture')}
            value={pipeline.measured ? `${pipeline.capture_fps.toFixed(1)} fps` : '—'}
          />
          <Metric
            label={t('stats.encode')}
            value={pipeline.measured ? `${pipeline.encode_fps.toFixed(1)} fps` : '—'}
          />
          <Metric label={t('stats.bitrate')} value={formatKbps(pipeline.kbps)} />
          <Metric
            label={t('stats.dropped')}
            value={`${percent(pipeline.drop_ratio)} (${pipeline.dropped})`}
          />
          <Metric
            label={t('stats.sessions')}
            value={`${totals.authenticated_sessions}/${totals.sessions}`}
          />
          <Metric
            label={t('stats.memory')}
            value={memory(totals.rss_bytes)}
          />
          <Metric
            label={t('stats.cpu')}
            value={totals.cpu_measured ? `${totals.cpu_percent.toFixed(0)}%` : '—'}
          />
          <Metric label={t('stats.backend')} value={backend} />
          <Metric label={t('stats.inputBackend')} value={inputBackend} />
          {display && display.count > 0 ? (
            <Metric
              label={t('stats.displays', { value: '' }).trim()}
              value={`${display.count} · ${display.width}×${display.height}`}
            />
          ) : null}
        </div>
        {stats.sessions.length > 0 ? (
          <div className="mt-2 space-y-1 border-t border-line-soft pt-2">
            {stats.sessions.map((session) => (
              <div
                key={session.id}
                className="flex items-center gap-2 text-[10px] tabular-nums text-muted"
              >
                <span className="font-medium text-ink">#{session.id}</span>
                <span className="truncate">{session.intent || '—'}</span>
                <span className="ml-auto shrink-0">
                  {session.viewer.paint_fps > 0
                    ? `${session.viewer.paint_fps.toFixed(0)} fps`
                    : '—'}
                </span>
              </div>
            ))}
          </div>
        ) : (
          <div className="mt-2 border-t border-line-soft pt-1.5 text-[10px] text-muted/80">
            {t('stats.noSessions')}
          </div>
        )}
        <button
          type="button"
          className="btn btn-quiet mt-2 h-6 w-full gap-1 text-[10px]"
          onClick={() => void load()}
          title={t('service.refresh')}
        >
          <RefreshCw size={11} />
          {t('service.refresh')}
        </button>
      </div>
    </details>
  )
}
