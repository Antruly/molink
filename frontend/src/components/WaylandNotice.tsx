import { Info, X } from 'lucide-react'
import { useState } from 'react'
import { useTranslation } from 'react-i18next'
import {
  dismissWaylandNotice,
  shouldShowWaylandNotice,
  waylandNoticeDismissed,
  waylandNoticeKind,
} from '../lib/session-type'
import { useAppStore } from '../store/app'

/// A Wayland host captures and injects through xdg-desktop-portal. When the
/// user has not granted it, the core falls back to XWayland, which only
/// reaches XWayland applications. Two cases get different advice: nothing was
/// granted (restart and allow both), or screen sharing was granted without
/// remote control (re-authorize and enable remote control). It is an inline
/// bar (never a dialog) and its dismissal is remembered in localStorage.
export function WaylandNotice() {
  const { t } = useTranslation()
  const localMode = useAppStore((state) => state.localMode)
  const server = useAppStore((state) => state.server)
  const [dismissed, setDismissed] = useState(waylandNoticeDismissed)
  const kind = waylandNoticeKind(
    server?.session_type,
    server?.capture?.backend,
    server?.input?.backend,
  )

  if (!localMode || !shouldShowWaylandNotice(kind, dismissed)) {
    return null
  }

  const close = () => {
    dismissWaylandNotice()
    setDismissed(true)
  }

  return (
    <div
      role="status"
      className="mb-3 flex flex-wrap items-start gap-2 rounded-xl border border-warn/40 bg-warn/10 px-3 py-2 text-[11px]"
    >
      <Info size={15} className="mt-0.5 shrink-0 text-warn" />
      <div className="min-w-0 flex-1">
        <div className="text-[12px] font-medium text-ink">
          {t('wayland.title')}
        </div>
        <div className="mt-0.5 leading-relaxed text-muted">
          {kind === 'input-only'
            ? t('wayland.inputBody')
            : t('wayland.body')}
        </div>
      </div>
      <button
        type="button"
        onClick={close}
        className="grid h-5 w-5 shrink-0 place-items-center rounded-md text-muted transition hover:bg-warn/15 hover:text-ink"
        aria-label={t('wayland.dismiss')}
        title={t('wayland.dismiss')}
      >
        <X size={12} />
      </button>
    </div>
  )
}
