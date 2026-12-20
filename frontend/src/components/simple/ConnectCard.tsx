import {
  Eye,
  EyeOff,
  KeyRound,
  Monitor,
  Send,
} from 'lucide-react'
import { useState } from 'react'
import { useTranslation } from 'react-i18next'
import { SESSION_MODES } from '../../lib/session-modes'
import type { SessionIntent } from '../../store/app'
import { MODE_ICONS } from './mode-icons'

export function ConnectCard({
  mode,
  setMode,
  input,
  setInput,
  code,
  setCode,
  busy,
  error,
  forceRelay,
  onForceRelay,
  onSubmit,
  onControlHost,
}: {
  mode: SessionIntent
  setMode: (mode: SessionIntent) => void
  input: string
  setInput: (value: string) => void
  code: string
  setCode: (value: string) => void
  busy: boolean
  error: string | null
  forceRelay: boolean
  onForceRelay: (value: boolean) => void
  onSubmit: () => void
  /// Remote web access: control the machine serving this page, folded into
  /// the main card instead of a full-width banner.
  onControlHost?: () => void
}) {
  const { t } = useTranslation()
  const [showCode, setShowCode] = useState(false)
  const requestAccess = code.trim() === ''
  return (
    <section className="card p-4">
      <div className="flex items-start justify-between gap-3">
        <div className="min-w-0">
          <h2 className="text-[16px] font-semibold text-ink">
            {t('simple.connectTitle')}
          </h2>
          <p className="mt-0.5 text-[11px] text-muted">
            {t('simple.connectHint')}
          </p>
        </div>
        {onControlHost ? (
          <button
            type="button"
            className="btn h-8 shrink-0 gap-1.5 px-2.5 text-[11px]"
            onClick={onControlHost}
            title={t('simple.controlHostHint')}
          >
            <Monitor size={13} className="text-accent" />
            {t('simple.controlHost')}
          </button>
        ) : null}
      </div>

      <div
        role="tablist"
        aria-label={t('simple.modeDesktop')}
        className="mt-3 grid grid-cols-4 gap-1 rounded-xl border border-line bg-panel/60 p-1"
      >
        {SESSION_MODES.map((item) => {
          const Icon = MODE_ICONS[item.intent]
          const active = mode === item.intent
          return (
            <button
              key={item.intent}
              type="button"
              role="tab"
              aria-selected={active}
              onClick={() => setMode(item.intent)}
              className={
                'flex min-w-0 items-center justify-center gap-1.5 whitespace-nowrap rounded-lg px-2 py-1.5 text-[11px] transition sm:text-[12px] ' +
                (active
                  ? 'bg-surface text-accent shadow-sm'
                  : 'text-muted hover:text-ink')
              }
            >
              <Icon size={13} className="shrink-0" />
              <span className="truncate">{t(item.labelKey)}</span>
            </button>
          )
        })}
      </div>

      <form
        className="mt-3 space-y-2.5"
        onSubmit={(event) => {
          event.preventDefault()
          if (!busy) onSubmit()
        }}
      >
        <input
          className="field h-12 px-3.5 font-mono text-[18px] sm:text-[19px]"
          value={input}
          onChange={(event) => setInput(event.target.value)}
          placeholder={t('simple.targetPlaceholder')}
          autoFocus
          spellCheck={false}
          aria-label={t('simple.targetPlaceholder')}
        />

        <label className="relative flex h-10 items-center gap-2 rounded-[0.6rem] border border-line bg-panel px-3 transition focus-within:border-accent/70">
          <KeyRound size={14} className="shrink-0 text-muted" />
          <input
            className="h-full min-w-0 flex-1 bg-transparent text-[13px] text-ink outline-none placeholder:text-muted/60"
            value={code}
            onChange={(event) => setCode(event.target.value)}
            placeholder={t('simple.codePlaceholder')}
            type={showCode ? 'text' : 'password'}
            autoComplete="new-password"
            spellCheck={false}
            aria-label={t('simple.codePlaceholder')}
          />
          <button
            type="button"
            className="grid h-6 w-6 shrink-0 place-items-center rounded text-muted transition hover:bg-surface hover:text-ink"
            onClick={() => setShowCode((value) => !value)}
            title={showCode ? t('home.hide') : t('home.show')}
            aria-label={showCode ? t('home.hide') : t('home.show')}
          >
            {showCode ? <EyeOff size={13} /> : <Eye size={13} />}
          </button>
        </label>

        <div className="flex flex-wrap items-center justify-between gap-x-3 gap-y-1">
          <label className="flex items-center gap-1.5 text-[11px] text-muted">
            <input
              type="checkbox"
              className="h-3 w-3 accent-[var(--accent)]"
              checked={forceRelay}
              onChange={(event) => onForceRelay(event.target.checked)}
            />
            {t('simple.forceRelay')}
          </label>
          <span className="text-[10px] text-muted">
            {requestAccess ? t('simple.requestHint') : t('simple.codeHint')}
          </span>
        </div>

        <button
          type="submit"
          className="btn btn-primary h-12 w-full gap-2 text-[14px]"
          disabled={busy || input.trim() === ''}
        >
          <Send size={16} />
          {busy
            ? t('simple.connecting')
            : requestAccess
              ? t('simple.requestAccess')
              : t('simple.connect')}
        </button>

        {error ? (
          <div className="rounded-lg border border-danger/40 bg-danger/10 px-3 py-2 text-[11px] text-danger">
            {error}
          </div>
        ) : null}

        <div className="text-center text-[10px] text-muted">
          {t('simple.portHint')}
        </div>
      </form>
    </section>
  )
}
