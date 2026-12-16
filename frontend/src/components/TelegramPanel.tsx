import { Check, Copy, Loader2, RefreshCw, Send } from 'lucide-react'
import { useCallback, useEffect, useRef, useState } from 'react'
import { useTranslation } from 'react-i18next'
import { ApiError, fetchTelegramBind, type TelegramBind } from '../lib/api'
import { telegramEventLabelKey, telegramEvents } from '../lib/telegram-stats'
import { useAppStore } from '../store/app'

type LoadState = 'loading' | 'ready' | 'error' | 'unsupported'

function errorCode(caught: unknown): string {
  return caught instanceof ApiError ? caught.code : 'unknown'
}

/// Loopback-only bind status. The core prints the same six-digit code to the
/// console on startup when no chat id is configured, so this page is a
/// convenient copy of that code rather than a second source of truth.
export function TelegramPanel({
  onStatus,
}: {
  /// Lets the settings nav keep its Telegram dot in step with this panel's
  /// refreshes. The second argument names the hint key when no payload came
  /// back; it is omitted on success.
  onStatus?: (bind: TelegramBind | null, hintKey?: string) => void
} = {}) {
  const { t } = useTranslation()
  const token = useAppStore((state) => state.token)
  const [state, setState] = useState<LoadState>('loading')
  const [bind, setBind] = useState<TelegramBind | null>(null)
  const [copied, setCopied] = useState(false)
  const onStatusRef = useRef(onStatus)
  useEffect(() => {
    onStatusRef.current = onStatus
  })

  const refresh = useCallback(async () => {
    try {
      const next = await fetchTelegramBind(token ?? '')
      setBind(next)
      setState('ready')
      onStatusRef.current?.(next)
    } catch (caught) {
      const code = errorCode(caught)
      setBind(null)
      // Older cores have no bind endpoint; that is not an error worth
      // shouting about, just a row that cannot be rendered.
      const nextState = code === 'http_404' ? 'unsupported' : 'error'
      setState(nextState)
      onStatusRef.current?.(
        null,
        nextState === 'unsupported'
          ? 'telegram.unsupported'
          : 'telegram.error',
      )
    }
  }, [token])

  useEffect(() => {
    const initial = window.setTimeout(() => void refresh(), 0)
    return () => window.clearTimeout(initial)
  }, [refresh])

  const copyCode = async () => {
    if (!bind?.code) return
    try {
      await navigator.clipboard.writeText(bind.code)
      setCopied(true)
      window.setTimeout(() => setCopied(false), 1500)
    } catch {
      setCopied(false)
    }
  }

  const heading = (() => {
    if (state === 'loading') return t('telegram.loading')
    if (state === 'unsupported') return t('telegram.unsupported')
    if (state === 'error') return t('telegram.error')
    if (!bind?.enabled) return t('telegram.disabled')
    if (bind.bound) return t('telegram.bound')
    return t('telegram.waiting')
  })()

  const tone =
    state !== 'ready'
      ? 'bg-muted/60'
      : !bind?.enabled
        ? 'bg-muted/60'
        : bind.bound
          ? 'bg-emerald-500'
          : 'bg-amber-500'

  return (
    <div className="space-y-4">
      <div className="flex items-start justify-between gap-3">
        <div className="flex items-center gap-2">
          <Send size={15} className="text-accent" />
          <h3 className="text-[13px] font-medium">{t('telegram.title')}</h3>
        </div>
        <button
          type="button"
          onClick={() => {
            setState('loading')
            void refresh()
          }}
          disabled={state === 'loading'}
          className="inline-flex items-center gap-1 rounded-lg border border-line px-2 py-1 text-[11px] text-muted transition hover:bg-panel hover:text-ink disabled:opacity-50"
        >
          {state === 'loading' ? (
            <Loader2 size={12} className="animate-spin" />
          ) : (
            <RefreshCw size={12} />
          )}
          {t('telegram.refresh')}
        </button>
      </div>

      <div className="flex items-center gap-2 text-[12px]">
        <span aria-hidden="true" className={`h-2 w-2 rounded-full ${tone}`} />
        <span className="font-medium">{heading}</span>
        {state === 'ready' && bind?.bound && bind.chat_id ? (
          <span className="tabular-nums text-muted">
            {t('telegram.chat', { id: bind.chat_id })}
          </span>
        ) : null}
      </div>

      <p className="text-[12px] leading-relaxed text-muted">
        {t('telegram.hint')}
      </p>

      {state === 'ready' && bind?.enabled ? (
        <p className="text-[12px] text-muted">
          {t('telegram.subscribed', {
            events:
              telegramEvents(bind)
                .map((event) => t(telegramEventLabelKey(event)))
                .join(' · ') || t('stats.telegramEventsNone'),
          })}
        </p>
      ) : null}

      {state === 'ready' && bind && !bind.enabled ? (
        <p className="rounded-lg border border-line bg-panel/40 px-3 py-2 text-[12px] leading-relaxed text-muted">
          {t('telegram.disabledHint')}
        </p>
      ) : null}

      {state === 'ready' && bind?.enabled && !bind.bound && bind.code ? (
        <div className="space-y-2 rounded-lg border border-line bg-panel/40 px-3 py-3">
          <div className="text-[11px] text-muted">{t('telegram.codeLabel')}</div>
          <div className="flex items-center gap-2">
            <code className="rounded-md border border-line bg-surface px-3 py-1.5 text-[18px] tracking-[0.2em] tabular-nums">
              {bind.code}
            </code>
            <button
              type="button"
              onClick={() => void copyCode()}
              className="inline-flex items-center gap-1 rounded-lg border border-line px-2 py-1.5 text-[11px] text-muted transition hover:bg-panel hover:text-ink"
            >
              {copied ? <Check size={12} /> : <Copy size={12} />}
              {copied ? t('telegram.copied') : t('telegram.copy')}
            </button>
          </div>
          <p className="text-[12px] leading-relaxed text-muted">
            {t('telegram.waitingHint', { code: bind.code })}
          </p>
          <p className="text-[11px] leading-relaxed text-muted/80">
            {t('telegram.consoleHint')}
          </p>
        </div>
      ) : null}

      {state === 'ready' && bind?.enabled && bind.bound ? (
        <p className="rounded-lg border border-line bg-panel/40 px-3 py-2 text-[12px] leading-relaxed text-muted">
          {t('telegram.boundHint')}
        </p>
      ) : null}
    </div>
  )
}
