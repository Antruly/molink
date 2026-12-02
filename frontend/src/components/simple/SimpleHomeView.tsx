import { Monitor } from 'lucide-react'
import { useState } from 'react'
import { useTranslation } from 'react-i18next'
import { ApiError, lookupDevice } from '../../lib/api'
import { homeLayout } from '../../lib/host-only'
import { parseTarget } from '../../lib/target'
import { addSessionToWindow, isSessionsWindow } from '../../lib/windows'
import { useAppStore, type SessionIntent } from '../../store/app'
import { ServiceNotice } from '../ServiceNotice'
import { WaylandNotice } from '../WaylandNotice'
import { ConnectCard } from './ConnectCard'
import { DeviceList, type DeviceItem } from './DeviceList'
import { NoticePanel } from './NoticePanel'
import { SelfCard } from './SelfCard'
import { StatusBar } from './StatusBar'

export function SimpleHomeView() {
  const { t } = useTranslation()
  const localMode = useAppStore((state) => state.localMode)
  const server = useAppStore((state) => state.server)
  const token = useAppStore((state) => state.token)
  const createSession = useAppStore((state) => state.createSession)
  const newConnectionMode = useAppStore((state) => state.newConnectionMode)
  const preferredMode = useAppStore((state) => state.preferredMode)
  const device = useAppStore((state) => state.device)
  const forceRelay = useAppStore((state) => state.forceRelay)
  const setForceRelay = useAppStore((state) => state.setForceRelay)

  const [mode, setMode] = useState<SessionIntent>('desktop')
  const input = useAppStore((state) => state.connectDraft.input)
  const code = useAppStore((state) => state.connectDraft.code)
  const setConnectDraft = useAppStore((state) => state.setConnectDraft)
  const setInput = (value: string) => setConnectDraft({ input: value })
  const setCode = (value: string) => setConnectDraft({ code: value })
  const [busy, setBusy] = useState(false)
  const [error, setError] = useState<string | null>(null)
  const [notice, setNotice] = useState<string | null>(null)

  // Host-only: every outbound target is hidden and the only action is the
  // loopback self-connection. The core enforces the same rule.
  const layout = homeLayout(
    server?.host_only,
    server?.bound_port ?? server?.port,
  )

  const flash = (message: string) => {
    setNotice(message)
    window.setTimeout(() => setNotice(null), 2600)
  }

  const connect = (item: DeviceItem, intent: SessionIntent, tokenValue?: string) => {
    const token = (tokenValue ?? code).trim()
    const requestAccess = token === ''
    const target = {
      host: item.host,
      port: item.port,
      token,
      label: item.label,
      intent,
    }
    // `sessions` is the shared tabbed window that stays open for later
    // connections; `tab` keeps everything in this window. A blocked popup
    // falls through to a tab here.
    // Inside the session window the connect page is one of its tabs, so the
    // new session belongs here instead of another window.
    const opened =
      newConnectionMode === 'sessions' && !isSessionsWindow()
        ? addSessionToWindow(target)
        : false
    if (opened) {
      if (requestAccess) flash(t('simple.requestSent'))
      setError(null)
      return
    }
    createSession(
      item.host,
      item.port,
      token,
      item.label,
      // Remember the code per device: a single click on its card later can
      // echo it (masked) without retyping.
      !requestAccess,
      requestAccess,
      preferredMode,
      intent,
      item.id,
      item.platform,
      item.avatar,
    )
    if (requestAccess) flash(t('simple.requestSent'))
    setError(null)
  }

  // Remote web access: control the machine whose UI this page is served by.
  // The login token is a valid session token, so no code prompt is needed.
  // Hidden in the local shell, where the user is already on this machine.
  const controlHost = () => {
    if (!token) return
    const targetHost = window.location.hostname || server?.host || '127.0.0.1'
    const targetPort =
      Number(window.location.port) || server?.port || device?.port || 28418
    createSession(
      targetHost,
      targetPort,
      token,
      device?.device_name || device?.device_id || t('simple.controlHost'),
      false,
      false,
      preferredMode,
    )
  }

  const connectInput = async () => {
    setError(null)
    const target = parseTarget(input)
    if (!target) {
      setError(t('simple.badAddress'))
      return
    }
    setBusy(true)
    try {
      if (target.kind === 'id') {
        const info = server?.server
        if (!info?.enabled || !info.url) {
          setError(t('simple.serverRequired'))
          return
        }
        const device = await lookupDevice(info.url, token, target.id ?? '')
        if (!device.online) {
          setError(t('simple.deviceOffline'))
          return
        }
        const host = device.address || device.peer_ip
        connect(
          {
            key: `id:${device.id}`,
            id: device.id,
            host,
            port: device.port,
            label: device.name || device.display_id,
            platform: device.platform,
            avatar: device.avatar,
            source: 'recent',
            lastSeen: Date.now(),
          },
          mode,
          code,
        )
      } else {
        connect(
          {
            key: `host:${target.host}:${target.port}`,
            host: target.host,
            port: target.port,
            label: target.label,
            source: 'recent',
            lastSeen: Date.now(),
          },
          mode,
          code,
        )
      }
    } catch (caught) {
      if (caught instanceof ApiError) {
        if (caught.code === 'not_found' || caught.code === 'unknown_device') {
          setError(t('simple.deviceNotFound'))
        } else if (caught.code === 'ip_denied' || caught.code === 'ip_banned') {
          setError(t('simple.directoryDenied'))
        } else if (caught.code === 'rate_limited') {
          setError(t('simple.directoryBusy'))
        } else {
          setError(t('simple.lookupFailed'))
        }
      } else {
        setError(t('simple.lookupFailed'))
      }
    } finally {
      setBusy(false)
    }
  }

  if (layout.hostOnly) {
    const target = layout.localScreen
    return (
      <div className="mx-auto w-full max-w-2xl px-4 py-10 sm:px-6">
        <section className="card flex flex-col items-center gap-3 p-6 text-center">
          <Monitor size={28} className="text-accent" />
          <p className="max-w-md text-[13px] leading-relaxed text-muted">
            {t('simple.hostOnlyNotice')}
          </p>
          <button
            type="button"
            className="btn btn-primary h-10 gap-2 px-4 text-[12px]"
            disabled={target === null}
            onClick={() => {
              if (!target) return
              createSession(
                target.host,
                target.port,
                token,
                t('simple.viewLocalScreen'),
                false,
                token === '',
                preferredMode,
              )
            }}
          >
            <Monitor size={15} />
            {t('simple.viewLocalScreen')}
          </button>
        </section>
      </div>
    )
  }

  return (
    <div className="mx-auto w-full max-w-7xl px-4 py-3 sm:px-6">
      <ServiceNotice />
      <WaylandNotice />

      {!localMode && token ? (
        <div className="mb-3 flex flex-wrap items-center gap-3 rounded-xl border border-line bg-panel/50 px-3 py-2">
          <Monitor size={16} className="text-accent" />
          <div className="min-w-0 flex-1">
            <div className="text-[12px] font-medium text-ink">
              {t('simple.controlHost')}
            </div>
            <div className="mt-0.5 text-[11px] leading-relaxed text-muted">
              {t('simple.controlHostHint')}
            </div>
          </div>
          <button
            type="button"
            className="btn btn-primary h-8 shrink-0 gap-1.5 px-3 text-[11px]"
            onClick={controlHost}
          >
            <Monitor size={13} />
            {t('simple.controlHost')}
          </button>
        </div>
      ) : null}

      <div className="grid gap-3 lg:grid-cols-12">
        {localMode ? (
          <div className="lg:col-span-4">
            <SelfCard />
          </div>
        ) : null}
        <div className={localMode ? 'lg:col-span-8' : 'lg:col-span-12'}>
          <ConnectCard
            mode={mode}
            setMode={setMode}
            input={input}
            setInput={setInput}
            code={code}
            setCode={setCode}
            busy={busy}
            error={error}
            forceRelay={forceRelay}
            onForceRelay={setForceRelay}
            onSubmit={() => void connectInput()}
          />
        </div>
      </div>

      <div className="mt-3 grid gap-3 lg:grid-cols-12">
        <div className="lg:col-span-3">
          <NoticePanel />
        </div>
        <div className="lg:col-span-9">
          <DeviceList
            mode={mode}
            onPick={(item) => {
              // A single click only fills the form: the ID goes into the
              // input box and a remembered code is echoed (masked) into the
              // code field. Double-click or the mode buttons connect.
              const target =
                item.id && item.source !== 'lan'
                  ? item.id
                  : `${item.host}:${item.port}`
              setConnectDraft({
                input: target,
                ...(item.token ? { code: item.token } : {}),
              })
              setError(null)
            }}
            onConnect={(item, intent) => {
              const token = item.token || code.trim()
              connect(item, intent, token)
            }}
          />
        </div>
      </div>

      <StatusBar />

      {notice ? (
        <div className="fixed bottom-14 left-1/2 z-50 -translate-x-1/2 rounded-full border border-accent/40 bg-surface/95 px-4 py-2 text-[11px] text-accent shadow-2xl backdrop-blur">
          {notice}
        </div>
      ) : null}
    </div>
  )
}
