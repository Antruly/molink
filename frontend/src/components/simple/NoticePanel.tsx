import { useEffect, useState } from 'react'
import { ArrowUpRight, ChevronDown, Info, ShieldCheck } from 'lucide-react'
import { useTranslation } from 'react-i18next'
import { startUpdate, checkForUpdate, cachedUpdate, type UpdateInfo } from '../../lib/update'
import { useAppStore } from '../../store/app'

/// Collapsed by default: notices and hints stay one line high until the user
/// asks for them, so they never compete with the connect form.
export function NoticePanel() {
  const { t } = useTranslation()
  const localMode = useAppStore((state) => state.localMode)
  const server = useAppStore((state) => state.server)
  const device = useAppStore((state) => state.device)
  const version = server?.version ?? device?.version ?? ''
  const [update, setUpdate] = useState<UpdateInfo | null>(() =>
    cachedUpdate(version),
  )

  useEffect(() => {
    if (!localMode || !version) return
    let alive = true
    if (!update) {
      void checkForUpdate(version).then((info) => {
        if (alive && info) setUpdate(info)
      })
    }
    return () => {
      alive = false
    }
  }, [localMode, version, update])

  const info = server?.server
  const enabled = info?.enabled ?? true
  const online = info?.online ?? false
  const registered = info?.registered ?? false

  const statusText = !enabled
    ? t('simple.noticeServerOff')
    : registered && online
      ? t('simple.noticeServerOnline')
      : registered
        ? t('simple.noticeServerConnecting')
        : t('simple.noticeServerUnknown')

  return (
    <details className="group rounded-xl border border-line-soft bg-panel/30 px-3 py-1.5 text-[11px] text-muted">
      <summary className="flex cursor-pointer list-none items-center gap-2 [&::-webkit-details-marker]:hidden">
        <ShieldCheck size={13} className="shrink-0 text-accent" />
        <span className="shrink-0 text-[11px] font-medium text-ink">
          {t('simple.notices')}
        </span>
        <span className="flex min-w-0 items-center gap-1.5 truncate text-[11px]">
          <span
            className={
              'h-1.5 w-1.5 shrink-0 rounded-full ' +
              (!enabled ? 'bg-muted' : online ? 'bg-accent' : registered ? 'bg-warn' : 'bg-danger')
            }
          />
          <span className="truncate">{statusText}</span>
        </span>
        {update ? (
          <span className="chip chip-on hidden !px-1.5 !py-0 sm:inline-flex">
            {t('simple.updateAvailable', { version: update.version })}
          </span>
        ) : null}
        <ChevronDown
          size={13}
          className="ml-auto shrink-0 transition group-open:rotate-180"
        />
      </summary>
      <div className="mt-2 space-y-1.5 border-t border-line-soft pt-2">
        <div className="flex gap-1.5 text-[10px] leading-relaxed">
          <Info size={12} className="mt-0.5 shrink-0 text-accent" />
          {t('simple.natHint')}
        </div>
        {update ? (
          <div className="flex flex-wrap items-center gap-2">
            <span className="text-[10px] text-accent">
              {t('simple.updateAvailable', { version: update.version })}
            </span>
            <button
              type="button"
              className="flex items-center gap-1 rounded-lg bg-accent px-2 py-1 text-[10px] font-medium text-on-accent"
              onClick={() => startUpdate(update)}
            >
              <ArrowUpRight size={11} />
              {t('simple.updateNow')}
            </button>
          </div>
        ) : null}
        {server?.open_sessions ? (
          <div className="text-[10px]">
            {t('simple.activeSessions', { count: server.open_sessions })}
          </div>
        ) : null}
      </div>
    </details>
  )
}
