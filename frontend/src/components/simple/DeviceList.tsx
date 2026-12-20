import { useCallback, useEffect, useMemo, useState } from 'react'
import {
  ArrowDown,
  ArrowUp,
  LayoutGrid,
  List,
  PencilLine,
  RefreshCw,
  Star,
  Trash2,
} from 'lucide-react'
import { useTranslation } from 'react-i18next'
import { lookupDevices, type PeerStatus } from '../../lib/api'
import { deviceNoteKey } from '../../lib/device-note'
import { formatRelative } from '../../lib/format'
import { SESSION_MODES } from '../../lib/session-modes'
import { useAppStore, type SessionIntent } from '../../store/app'
import { DeviceNoteDialog } from '../DeviceNoteDialog'
import { MODE_ICONS } from './mode-icons'

export interface DeviceItem {
  key: string
  id?: string
  host: string
  port: number
  label: string
  platform?: string
  avatar?: string
  online?: boolean
  source: 'recent' | 'saved' | 'lan'
  token?: string
  lastSeen: number
}

type Tab = 'recent' | 'saved' | 'lan' | 'online'
type DeviceView = 'list' | 'cards'

const VISIBLE_LIMIT = 5
const CARD_VISIBLE_LIMIT = 6
const DEVICE_VIEW_KEY = 'molink.deviceView'

function initialDeviceView(): DeviceView {
  try {
    return window.localStorage.getItem(DEVICE_VIEW_KEY) === 'cards'
      ? 'cards'
      : 'list'
  } catch {
    return 'list'
  }
}

export function DeviceList({
  mode,
  onPick,
  onConnect,
}: {
  mode: SessionIntent
  /// Single click: fill the connect form instead of starting a session.
  onPick: (item: DeviceItem) => void
  /// Double click or an explicit mode button: connect now.
  onConnect: (item: DeviceItem, intent: SessionIntent) => void
}) {
  const { t } = useTranslation()
  const recents = useAppStore((state) => state.recents)
  const savedDevices = useAppStore((state) => state.savedDevices)
  const nearby = useAppStore((state) => state.nearby)
  const localMode = useAppStore((state) => state.localMode)
  const server = useAppStore((state) => state.server)
  const token = useAppStore((state) => state.token)
  const forgetRecent = useAppStore((state) => state.forgetRecent)
  const refreshDiscovery = useAppStore((state) => state.refreshDiscovery)
  const saveDevice = useAppStore((state) => state.saveDevice)
  const removeSavedDevice = useAppStore((state) => state.removeSavedDevice)
  const patchSavedDevice = useAppStore((state) => state.patchSavedDevice)
  const deviceNotes = useAppStore((state) => state.deviceNotes)
  const setDeviceNote = useAppStore((state) => state.setDeviceNote)

  const [tab, setTab] = useState<Tab>('recent')
  const [view, setViewState] = useState<DeviceView>(initialDeviceView)
  const [expanded, setExpanded] = useState(false)
  const [noteItem, setNoteItem] = useState<DeviceItem | null>(null)
  const [peers, setPeers] = useState<Record<string, PeerStatus>>({})
  const [nowTick, setNowTick] = useState(() => Date.now())

  useEffect(() => {
    const timer = window.setInterval(() => setNowTick(Date.now()), 15000)
    return () => window.clearInterval(timer)
  }, [])

  const serverInfo = server?.server
  const serverUrl = serverInfo?.url ?? ''
  const serverEnabled = serverInfo?.enabled ?? true

  useEffect(() => {
    if (!localMode) return
    void refreshDiscovery()
    const timer = window.setInterval(() => void refreshDiscovery(), 3000)
    return () => window.clearInterval(timer)
  }, [localMode, refreshDiscovery])

  const trackedIds = useMemo(() => {
    const ids = new Set<string>()
    for (const device of savedDevices) {
      if (device.id) ids.add(device.id)
    }
    for (const recent of recents) {
      if (recent.id) ids.add(recent.id)
    }
    return Array.from(ids).slice(0, 20)
  }, [savedDevices, recents])

  const refreshPeers = useCallback(async () => {
    if (!serverEnabled || !serverUrl || trackedIds.length === 0) {
      setPeers({})
      return
    }
    try {
      const list = await lookupDevices(serverUrl, token, trackedIds)
      const next: Record<string, PeerStatus> = {}
      for (const peer of list) {
        next[peer.id] = peer
        patchSavedDevice(peer.id, {
          label: peer.name,
          platform: peer.platform,
          avatar: peer.avatar,
        })
      }
      setPeers(next)
    } catch {
      // The directory may be offline; keep the previous statuses.
    }
  }, [serverEnabled, serverUrl, trackedIds, patchSavedDevice])

  useEffect(() => {
    const initial = window.setTimeout(() => void refreshPeers(), 0)
    const timer = window.setInterval(() => void refreshPeers(), 30000)
    return () => {
      window.clearTimeout(initial)
      window.clearInterval(timer)
    }
  }, [refreshPeers])

  const recentItems = useMemo<DeviceItem[]>(
    () =>
      recents.map((recent) => {
        const peer = recent.id ? peers[recent.id] : undefined
        return {
          key: `recent:${recent.host}:${recent.port}`,
          id: recent.id,
          host: recent.host,
          port: recent.port,
          label: peer?.name || recent.label,
          platform: peer?.platform || recent.platform,
          avatar: peer?.avatar || recent.avatar,
          online: peer?.online,
          source: 'recent',
          token: recent.token,
          lastSeen: recent.at,
        }
      }),
    [recents, peers],
  )

  const savedItems = useMemo<DeviceItem[]>(
    () =>
      savedDevices.map((device) => {
        const peer = device.id ? peers[device.id] : undefined
        return {
          key: device.key,
          id: device.id,
          host: device.host,
          port: device.port,
          label: peer?.name || device.label,
          platform: peer?.platform || device.platform,
          avatar: peer?.avatar || device.avatar,
          online: peer?.online,
          source: 'saved',
          token: device.token,
          lastSeen: device.savedAt,
        }
      }),
    [savedDevices, peers],
  )

  const lanItems = useMemo<DeviceItem[]>(
    () =>
      nearby.map((peer) => ({
        key: `lan:${peer.device_id}`,
        id: peer.device_id,
        host: peer.host,
        port: peer.port,
        label: peer.name || peer.device_id,
        platform: peer.platform,
        online: nowTick - peer.last_seen_ms < 30000,
        source: 'lan',
        lastSeen: peer.last_seen_ms,
      })),
    [nearby, nowTick],
  )

  const onlineItems = useMemo<DeviceItem[]>(() => {
    const byId = new Map<string, DeviceItem>()
    for (const item of [...savedItems, ...recentItems]) {
      if (!item.id || byId.has(item.id)) continue
      const peer = peers[item.id]
      byId.set(item.id, {
        ...item,
        label: peer?.name || item.label,
        platform: peer?.platform || item.platform,
        avatar: peer?.avatar || item.avatar,
        online: peer?.online,
      })
    }
    return Array.from(byId.values()).sort((a, b) => {
      if (Boolean(a.online) !== Boolean(b.online)) return a.online ? -1 : 1
      return a.label.localeCompare(b.label)
    })
  }, [savedItems, recentItems, peers])

  const items =
    tab === 'recent'
      ? recentItems
      : tab === 'saved'
        ? savedItems
        : tab === 'lan'
          ? lanItems
          : onlineItems

  const setView = (next: DeviceView) => {
    setViewState(next)
    setExpanded(false)
    try {
      window.localStorage.setItem(DEVICE_VIEW_KEY, next)
    } catch {
      // Storage may be unavailable; the current page still switches.
    }
  }

  // List shows five compact rows; card view fits two rows of three so the
  // home page stays within one 1280x800 screen without vertical scrolling.
  const visibleLimit = view === 'cards' ? CARD_VISIBLE_LIMIT : VISIBLE_LIMIT
  const visibleItems = expanded ? items : items.slice(0, visibleLimit)

  const isSaved = (item: DeviceItem) =>
    savedDevices.some(
      (device) =>
        (item.id && device.id === item.id) ||
        (device.host === item.host && device.port === item.port),
    )

  const toggleSaved = (item: DeviceItem) => {
    const existing = savedDevices.find(
      (device) =>
        (item.id && device.id === item.id) ||
        (device.host === item.host && device.port === item.port),
    )
    if (existing) {
      removeSavedDevice(existing.key)
      return
    }
    saveDevice({
      id: item.id,
      host: item.host,
      port: item.port,
      label: item.label,
      platform: item.platform,
      avatar: item.avatar,
      token: item.token,
    })
  }

  const onlineDot = (item: DeviceItem) => {
    if (item.online === undefined) {
      return <span className="h-2 w-2 shrink-0 rounded-full bg-muted/40" title={t('simple.statusUnknown')} />
    }
    return (
      <span
        className={
          'h-2 w-2 shrink-0 rounded-full ' +
          (item.online ? 'bg-accent shadow-[0_0_6px_var(--accent)]' : 'bg-muted/40')
        }
        title={item.online ? t('simple.online') : t('simple.offline')}
      />
    )
  }

  const quickActions = (item: DeviceItem) => (
    <div className="flex shrink-0 items-center gap-0.5">
      {SESSION_MODES.map(({ intent, labelKey }) => {
        const Icon = MODE_ICONS[intent]
        const label = t(labelKey)
        return (
          <button
            key={intent}
            type="button"
            className="grid h-6 w-6 place-items-center rounded-md text-muted transition hover:bg-panel hover:text-ink"
            title={label}
            aria-label={label}
            onClick={(event) => {
              event.stopPropagation()
              onConnect(item, intent)
            }}
          >
            <Icon size={13} />
          </button>
        )
      })}
    </div>
  )

  const forgetButton = (item: DeviceItem) => {
    if (item.source !== 'recent') return null
    return (
      <button
        type="button"
        className="grid h-6 w-6 place-items-center rounded-md text-muted transition hover:bg-danger/10 hover:text-danger"
        title={t('home.forget')}
        aria-label={t('home.forget')}
        onClick={(event) => {
          event.stopPropagation()
          forgetRecent(item.lastSeen)
        }}
      >
        <Trash2 size={13} />
      </button>
    )
  }

  const noteFor = (item: DeviceItem): string =>
    deviceNotes[deviceNoteKey(item.label)] ?? ''

  const noteButton = (item: DeviceItem) => (
    <button
      type="button"
      className="grid h-6 w-6 place-items-center rounded-md text-muted transition hover:bg-panel hover:text-ink"
      title={t('deviceNote.edit')}
      aria-label={t('deviceNote.edit')}
      onClick={(event) => {
        event.stopPropagation()
        setNoteItem(item)
      }}
    >
      <PencilLine size={13} />
    </button>
  )

  const starButton = (item: DeviceItem) => {
    const saved = isSaved(item)
    return (
      <button
        type="button"
        className={
          'grid h-6 w-6 place-items-center rounded-md transition hover:bg-panel ' +
          (saved ? 'text-warn' : 'text-muted hover:text-ink')
        }
        title={saved ? t('simple.unsave') : t('simple.save')}
        aria-label={saved ? t('simple.unsave') : t('simple.save')}
        onClick={(event) => {
          event.stopPropagation()
          toggleSaved(item)
        }}
      >
        <Star size={13} fill={saved ? 'currentColor' : 'none'} />
      </button>
    )
  }

  const tabs: Array<{ value: Tab; label: string; count?: number }> = [
    { value: 'recent', label: t('simple.recent'), count: recentItems.length },
    { value: 'saved', label: t('simple.saved'), count: savedItems.length },
    { value: 'lan', label: t('simple.lan'), count: lanItems.length },
    { value: 'online', label: t('simple.onlineDevices'), count: onlineItems.length },
  ]

  const emptyText =
    tab === 'recent'
      ? t('simple.noRecent')
      : tab === 'saved'
        ? t('simple.noSaved')
        : tab === 'lan'
          ? localMode
            ? t('simple.noLan')
            : t('simple.lanLocalOnly')
          : !serverEnabled
            ? t('simple.serverDisabledHint')
            : t('simple.noOnline')

  return (
    <section className="card flex flex-col p-0">
      <div className="flex items-center gap-2 border-b border-line-soft px-3 py-1.5">
        <div className="flex min-w-0 items-center gap-0.5 overflow-x-auto">
          {tabs.map((item) => (
            <button
              key={item.value}
              type="button"
              className={
                'shrink-0 rounded-full px-2.5 py-1 text-[11px] transition ' +
                (tab === item.value
                  ? 'bg-accent-soft text-accent'
                  : 'text-muted hover:bg-panel hover:text-ink')
              }
              onClick={() => {
                setTab(item.value)
                setExpanded(false)
              }}
            >
              {item.label}
              {typeof item.count === 'number' && item.count > 0 ? (
                <span className="ml-1 text-[9px] opacity-70">{item.count}</span>
              ) : null}
            </button>
          ))}
        </div>
        <div className="ml-auto flex shrink-0 items-center gap-1">
          <div
            className="flex items-center rounded-md border border-line-soft bg-panel/40 p-0.5"
            role="group"
            aria-label={t('simple.viewMode')}
          >
            {(
              [
                { value: 'list', label: t('simple.listView'), Icon: List },
                { value: 'cards', label: t('simple.cardView'), Icon: LayoutGrid },
              ] as const
            ).map(({ value, label, Icon }) => (
              <button
                key={value}
                type="button"
                className={
                  'grid h-6 w-6 place-items-center rounded transition ' +
                  (view === value
                    ? 'bg-surface text-accent shadow-sm'
                    : 'text-muted hover:text-ink')
                }
                title={label}
                aria-label={label}
                aria-pressed={view === value}
                data-testid={`device-view-${value}`}
                onClick={() => setView(value)}
              >
                <Icon size={13} />
              </button>
            ))}
          </div>
          {tab === 'lan' ? (
            <button
              type="button"
              className="btn btn-quiet h-7 gap-1 !px-2 text-[11px]"
              title={t('simple.scan')}
              onClick={() => void refreshDiscovery()}
            >
              <RefreshCw size={12} />
              {t('simple.scan')}
            </button>
          ) : null}
          {tab === 'recent' && recents.length > 0 ? (
            <button
              type="button"
              className="grid h-7 w-7 place-items-center rounded-md text-muted transition hover:bg-danger/10 hover:text-danger"
              title={t('simple.clearRecent')}
              aria-label={t('simple.clearRecent')}
              onClick={() => {
                if (!window.confirm(t('simple.clearRecentConfirm'))) return
                for (const recent of [...recents]) forgetRecent(recent.at)
              }}
            >
              <Trash2 size={13} />
            </button>
          ) : null}
        </div>
      </div>

      {items.length === 0 ? (
        <div className="px-4 py-5 text-center text-[12px] text-muted">
          {emptyText}
        </div>
      ) : (
        <>
          {view === 'list' ? (
            <div className="divide-y divide-line-soft/60">
              {visibleItems.map((item) => (
                <div
                  key={item.key}
                  role="button"
                  tabIndex={0}
                  className="group relative flex cursor-pointer items-center gap-2 px-3 py-1.5 text-[12px] transition hover:bg-panel/45"
                  title={t('simple.clickToFill')}
                  onClick={() => onPick(item)}
                  onDoubleClick={() => onConnect(item, mode)}
                  onKeyDown={(event) => {
                    if (event.key === 'Enter' || event.key === ' ') {
                      event.preventDefault()
                      onPick(item)
                    }
                  }}
                >
                  {onlineDot(item)}
                  <span className="min-w-0 max-w-[36%] truncate text-[12px] font-medium text-ink">
                    {noteFor(item) || item.label}
                  </span>
                  <span className="min-w-0 flex-1 truncate font-mono text-[11px] text-muted">
                    {item.id || `${item.host}:${item.port}`}
                  </span>
                  <span className="shrink-0 whitespace-nowrap text-[10px] tabular-nums text-muted">
                    {item.lastSeen ? formatRelative(item.lastSeen) : ''}
                  </span>
                  <div className="invisible absolute right-2 top-1/2 flex -translate-y-1/2 items-center gap-0.5 rounded-md border border-line bg-surface/95 px-1 py-0.5 shadow-sm group-hover:visible group-focus-within:visible">
                    {quickActions(item)}
                    {noteButton(item)}
                    {forgetButton(item)}
                    {starButton(item)}
                  </div>
                </div>
              ))}
            </div>
          ) : (
            <div className="grid grid-cols-1 gap-2 p-2.5 sm:grid-cols-2 xl:grid-cols-3">
              {visibleItems.map((item) => {
                const badges: string[] = []
                if (item.platform) badges.push(item.platform)
                if (item.source === 'lan') badges.push(t('simple.lan'))
                else if (item.source === 'saved') badges.push(t('simple.saved'))
                else if (!item.platform) badges.push(t('simple.recent'))
                return (
                  <div
                    key={item.key}
                    role="button"
                    tabIndex={0}
                    data-testid="device-card"
                    className="group relative flex min-h-[88px] cursor-pointer flex-col justify-between gap-1.5 rounded-lg border border-line-soft bg-surface p-2.5 text-[12px] transition hover:border-accent/40 hover:bg-panel/45"
                    title={t('simple.clickToFill')}
                    onClick={() => onPick(item)}
                    onDoubleClick={() => onConnect(item, mode)}
                    onKeyDown={(event) => {
                      if (event.key === 'Enter' || event.key === ' ') {
                        event.preventDefault()
                        onPick(item)
                      }
                    }}
                  >
                    <div className="flex min-w-0 items-center gap-1.5">
                      {onlineDot(item)}
                      <span className="min-w-0 flex-1 truncate text-[12px] font-medium text-ink">
                        {noteFor(item) || item.label}
                      </span>
                    </div>
                    <span className="min-w-0 truncate font-mono text-[11px] text-muted">
                      {item.id || `${item.host}:${item.port}`}
                    </span>
                    <div className="flex min-w-0 items-center gap-2">
                      <div className="flex min-w-0 flex-1 items-center gap-1 overflow-hidden">
                        {badges.map((badge) => (
                          <span
                            key={badge}
                            className="max-w-[110px] truncate rounded-full border border-line-soft bg-panel/60 px-1.5 py-0.5 text-[9px] leading-none text-muted"
                          >
                            {badge}
                          </span>
                        ))}
                      </div>
                      <span className="shrink-0 whitespace-nowrap text-[10px] tabular-nums text-muted">
                        {item.lastSeen ? formatRelative(item.lastSeen) : ''}
                      </span>
                    </div>
                    <div className="invisible absolute right-1.5 top-1.5 flex items-center gap-0.5 rounded-md border border-line bg-surface/95 px-1 py-0.5 shadow-sm group-hover:visible group-focus-within:visible">
                      {quickActions(item)}
                      {noteButton(item)}
                      {forgetButton(item)}
                      {starButton(item)}
                    </div>
                  </div>
                )
              })}
            </div>
          )}
          {items.length > visibleLimit ? (
            <button
              type="button"
              className="flex w-full items-center justify-center gap-1 border-t border-line-soft py-1.5 text-[11px] text-accent transition hover:bg-panel/40"
              onClick={() => setExpanded((value) => !value)}
            >
              {expanded ? (
                <>
                  <ArrowUp size={12} />
                  {t('simple.collapse')}
                </>
              ) : (
                <>
                  <ArrowDown size={12} />
                  {t('simple.expandAll', { count: items.length })}
                </>
              )}
            </button>
          ) : null}
        </>
      )}

      <DeviceNoteDialog
        open={noteItem !== null}
        name={noteItem?.label ?? ''}
        value={noteItem ? noteFor(noteItem) : ''}
        onClose={() => setNoteItem(null)}
        onSave={(note) => {
          if (noteItem) setDeviceNote(noteItem.label, note)
        }}
      />
    </section>
  )
}
