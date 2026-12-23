import { Activity, RefreshCw, X } from 'lucide-react'
import { useCallback, useEffect, useState } from 'react'
import { useTranslation } from 'react-i18next'
import { fetchHostStats, postKickSession, type HostStats } from '../../lib/api'
import { statsAudioQuality, audioFormatText, audioVerdict } from '../../lib/audio-stats'
import { clipboardVerdict } from '../../lib/clipboard-stats'
import {
  captureBackendView,
  captureKeyframesView,
  capturePathView,
} from '../../lib/capture-stats'
import { inputVerdict } from '../../lib/input-stats'
import { sessionDropTrend, sessionPressureCounts, sessionPressureNote, sessionStale } from '../../lib/host-congestion'
import { formatKbps, inputAgo, memorySize, streamCodecLabel, streamSummary, trafficSize, uptimeSpan } from '../../lib/host-stream'
import { sessionTransport } from '../../lib/transport-stats'
import { viewerAckCadence, viewerAckView } from '../../lib/viewer-ack'
import {
  telegramApprovalCounts,
  telegramBindPhase,
  telegramEventDelivery,
  telegramEventLabelKey,
  telegramEvents,
} from '../../lib/telegram-stats'
import { useAppStore } from '../../store/app'

// Host channel vocabulary in the protocol's own order, so the summary row
// lists them the same way the welcome and /api/stats do.
const CHANNEL_ORDER = [
  'video',
  'audio',
  'input',
  'clipboard',
  'files',
  'chat',
  'terminal',
] as const

function percent(ratio: number): string {
  if (!Number.isFinite(ratio) || ratio <= 0) return '0%'
  return `${(ratio * 100).toFixed(ratio >= 0.1 ? 0 : 1)}%`
}

function Metric({
  label,
  value,
  hint,
}: {
  label: string
  value: string
  hint?: string
}) {
  return (
    <div
      className="flex min-w-0 items-baseline justify-between gap-1.5"
      data-metric={label}
    >
      <span className="shrink-0 text-[10px] text-muted">{label}</span>
      <span
        className="min-w-0 truncate text-right text-[11px] font-medium tabular-nums text-ink"
        title={hint ?? value}
      >
        {value}
      </span>
    </div>
  )
}

/// Always-open live host status shown under the self card in the left column.
/// Polls `/api/stats` while in local mode; values show an em dash until data
/// arrives or on cores without the endpoint.
export function HostStatsSummary() {
  const { t } = useTranslation()
  const localMode = useAppStore((state) => state.localMode)
  const token = useAppStore((state) => state.token)
  const server = useAppStore((state) => state.server)
  const [stats, setStats] = useState<HostStats | null>(null)
  const [kicking, setKicking] = useState<number | null>(null)

  const load = useCallback(async () => {
    if (!token) return
    try {
      setStats(await fetchHostStats(token))
    } catch {
      // Hosts without /api/stats, or a failed poll: keep the last reading.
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

  if (!localMode) return null

  const kick = async (id: number) => {
    if (!token || kicking !== null) return
    setKicking(id)
    try {
      await postKickSession(token, id)
    } catch {
      // The next poll shows whether the session is still there; a failed kick
      // needs no separate banner, the row stays as it was.
    } finally {
      setKicking(null)
      void load()
    }
  }

  const sessions = stats?.sessions ?? []
  const pipeline = stats?.pipeline
  const totals = stats?.totals
  const display = stats?.display
  const viewers = stats
    ? stats.sessions.filter((session) => session.authenticated).length
    : null
  const measured = Boolean(pipeline?.measured)

  // Loopback hub state: an available hub names its format, listener count
  // and bitrate; a down hub says so with the host's own reason; an older
  // core without the block hides the rows instead of printing zeros.
  const audio = audioVerdict(stats?.audio)
  // Which loopback profile the hub is encoding at, the same value the
  // settings page edits; a hub without a reported profile hides the row.
  const audioQuality = statsAudioQuality(stats?.audio?.quality)
  const audioQualityLabel =
    audioQuality === 'high'
      ? t('stats.audioQualityHigh')
      : audioQuality === 'low'
        ? t('stats.audioQualityLow')
        : audioQuality === 'balanced'
          ? t('stats.audioQualityBalanced')
          : ''

  // Clipboard diagnostics: the same three answers as the full stats card —
  // copies that landed here (and how many kept their formatting), copies made
  // here and offered to viewers, and pictures over the pull channel. An absent
  // block (older core) hides the rows instead of printing a zero.
  const clipboard = clipboardVerdict(stats?.clipboard)
  // The capture backend row says the same words as the home page's screen
  // chip and the full stats card: the real grabber's name (marked stopped
  // when the capture loop is not running) or why the host is on synthetic
  // frames, with that reason on hover.
  const captureBackend = captureBackendView(stats?.capture)
  // Which backend turns this viewer's input into host events, in the same
  // words as the full stats card: a backend that exists but cannot reach the
  // desktop says so with the host's reason on hover. An absent block (older
  // core) hides the row instead of printing a dash.
  const hostInput = inputVerdict(stats?.input)
  const captureBackendHint =
    captureBackend?.hint === null || captureBackend?.hint === undefined
      ? undefined
      : captureBackend.hint.kind === 'backend'
        ? t('session.captureBackendHint', { backend: captureBackend.hint.value })
        : captureBackend.hint.value
  // How the host notices screen changes (damage watch / timer polling / DXGI
  // rectangles) with the read-count explanation on hover. A core without a
  // change source hides the row instead of printing a dash.
  const capturePath = capturePathView(stats?.capture)
  // How often the capture published a keyframe: a viewer asking for one or an
  // encoder rebuild shows up here before the bandwidth spike is noticed. A
  // core without the counters hides the row instead of printing 0/0.
  const captureKeyframes = captureKeyframesView(stats?.capture)

  // Telegram alerts: only shown when the host says the bot is enabled, so a
  // core without a token (or without the feature) keeps the row hidden.
  // While the bind code is still waiting nobody is receiving messages, hence
  // the "waiting for bind" value instead of a misleading 0 sent / 0 failed.
  const telegram = stats?.telegram?.enabled ? stats.telegram : null
  const telegramValue = !telegram
    ? ''
    : telegramBindPhase(telegram) === 'binding'
      ? t('stats.telegramBinding')
      : t('stats.telegramValue', {
          sent: telegram.sent ?? 0,
          failed: telegram.failed ?? 0,
        })
  const telegramHint = (() => {
    if (!telegram) return ''
    const delivery = telegramEventDelivery(telegram)
    const subscribed = t('stats.telegramHint', {
      events:
        telegramEvents(telegram)
          .map((event) => t(telegramEventLabelKey(event)))
          .join(' · ') || t('stats.telegramEventsNone'),
    })
    return delivery
      ? `${subscribed} · ${t('stats.telegramEventDelivery', {
          sent: delivery.sent,
          failed: delivery.failed,
          dropped: delivery.dropped,
        })}`
      : subscribed
  })()
  const telegramApproval = telegramApprovalCounts(stats?.telegram)
  const telegramApprovalValue = telegramApproval
    ? `${t('stats.telegramApprovalValue', {
        commands: telegramApproval.commands,
        approved: telegramApproval.approved,
        denied: telegramApproval.denied,
      })}${
        telegramApproval.ignored > 0
          ? ` · ${t('stats.telegramIgnored', { value: telegramApproval.ignored })}`
          : ''
      }${
        telegramApproval.stale > 0
          ? ` · ${t('stats.telegramStale', { value: telegramApproval.stale })}`
          : ''
      }`
    : ''

  const info = server?.server
  const enabled = info?.enabled ?? true
  const online = info?.online ?? false
  const registered = info?.registered ?? false
  const statusText = !enabled
    ? t('simple.lanOnly')
    : online
      ? t('simple.statusServerOnline')
      : registered
        ? t('simple.statusServerConnecting')
        : t('simple.statusServerOffline')
  const statusDot = !enabled
    ? 'bg-muted'
    : online
      ? 'bg-accent'
      : registered
        ? 'bg-warn'
        : 'bg-danger'
  const lastError = info?.last_error?.trim() ?? ''

  return (
    <section className="card flex flex-1 flex-col p-3 text-[11px]">
      <div className="flex items-center gap-2 pb-2">
        <Activity size={13} className="shrink-0 text-accent" />
        <span className="min-w-0 flex-1 truncate text-[12px] font-medium text-ink">
          {t('simple.liveStatus')}
        </span>
        {stats ? (
          // The full stats card's header chip, in its own two words: whether
          // the host has a measured capture window (`采集中`) or not yet
          // (`空闲`). Shown only after a reading landed, so the first poll
          // does not read as idle; the attribute lets the page probe find it.
          <span
            className={`shrink-0 rounded border px-1 text-[10px] leading-4 ${
              measured
                ? 'border-accent/40 text-accent'
                : 'border-line-soft text-muted'
            }`}
            data-live-state={measured ? 'live' : 'idle'}
          >
            {measured ? t('stats.live') : t('stats.idle')}
          </span>
        ) : null}
        <button
          type="button"
          className="grid h-5 w-5 shrink-0 place-items-center rounded text-muted transition hover:bg-panel hover:text-ink"
          onClick={() => void load()}
          title={t('service.refresh')}
          aria-label={t('service.refresh')}
        >
          <RefreshCw size={11} />
        </button>
      </div>
      <div className="grid flex-1 grid-cols-2 content-between gap-x-4 gap-y-1.5 border-t border-line-soft pt-2">
        <Metric
          label={t('stats.capture')}
          value={measured ? `${pipeline!.capture_fps.toFixed(1)} fps` : '—'}
        />
        <Metric
          label={t('stats.encode')}
          value={measured ? `${pipeline!.encode_fps.toFixed(1)} fps` : '—'}
        />
        {pipeline?.since_frame_ms !== undefined ? (
          // A still desktop produces no frames, so 0 fps is not a fault. The
          // pair says which: the frame age grows while the host keeps reading
          // (or ruling slots out), and both grow only when the loop stopped.
          <Metric
            label={t('stats.frameAge')}
            value={inputAgo(pipeline.since_frame_ms)}
            hint={t('stats.frameAgeHint', {
              read: inputAgo(pipeline.since_read_ms ?? 0),
              skipped: pipeline.grab_skips ?? 0,
            })}
          />
        ) : null}
        {pipeline?.state ? (
          // The ages need thresholds to become an answer; the host applies
          // them once and every surface prints the same verdict.
          <Metric
            label={t('stats.liveness')}
            value={t(`stats.livenessState.${pipeline.state}`)}
            hint={t('stats.livenessHint')}
          />
        ) : null}
        <Metric
          label={t('simple.liveViewers')}
          value={viewers === null ? '—' : String(viewers)}
        />
        <Metric
          label={t('stats.sessions')}
          value={
            totals ? `${totals.authenticated_sessions}/${totals.sessions}` : '—'
          }
        />
        {totals?.uptime_ms !== undefined ? (
          // How long this host process has been up, in the same words as the
          // full stats card; an older core without the field hides the row
          // instead of printing a dash or a made-up start time.
          <Metric
            label={t('stats.uptimeLabel')}
            value={uptimeSpan(totals.uptime_ms)}
          />
        ) : null}
        {pipeline?.queue_depth !== undefined ? (
          // Frames captured but not yet encoded: a non-zero reading explains
          // why the capture and encode rates diverge before drops show up.
          <Metric
            label={t('stats.queue')}
            value={String(pipeline.queue_depth)}
          />
        ) : null}
        <Metric
          label={t('stats.memory')}
          value={totals ? memorySize(totals.rss_bytes) : '—'}
          hint={
            totals && (totals.rss_peak_bytes ?? 0) > 0
              ? t('stats.memoryHint', {
                  peak: memorySize(totals.rss_peak_bytes ?? 0),
                })
              : undefined
          }
        />
        <Metric
          label={t('stats.cpu')}
          value={
            totals?.cpu_measured ? `${totals.cpu_percent.toFixed(1)}%` : '—'
          }
        />
        <Metric
          label={t('stats.dropped')}
          value={
            pipeline
              ? `${percent(pipeline.drop_ratio)} (${pipeline.dropped})`
              : '—'
          }
        />
        <Metric
          label={t('stats.bitrate')}
          value={pipeline ? formatKbps(pipeline.kbps) : '—'}
        />
        <Metric
          label={t('stats.backend')}
          value={
            captureBackend
              ? `${captureBackend.name}${
                  captureBackend.stopped ? ` (${t('stats.stopped')})` : ''
                }`
              : '—'
          }
          hint={captureBackendHint}
        />
        {capturePath ? (
          <Metric
            label={t('stats.capturePath')}
            value={t(capturePath.valueKey)}
            hint={`${t(capturePath.hintKey, capturePath.hintParams)}${
              capturePath.spread
                ? t('stats.capturePathSpread', capturePath.spread)
                : ''
            }`}
          />
        ) : null}
        {hostInput && hostInput.backend ? (
          <Metric
            label={t('stats.inputBackend')}
            value={`${hostInput.backend}${
              hostInput.available ? '' : ` (${t('stats.inputUnavailable')})`
            }`}
            hint={hostInput.note || undefined}
          />
        ) : null}
        {audio?.available ? (
          <>
            <Metric
              label={t('stats.audio')}
              value={`${audioFormatText(
                stats?.audio?.sample_rate ?? 0,
                stats?.audio?.channels ?? 0,
                t('stats.mono'),
                t('stats.stereo'),
              )} · ${t('stats.listeners', { value: stats?.audio?.listeners ?? 0 })}`}
              hint={
                audio.backend
                  ? t('stats.audioBackendHint', { backend: audio.backend })
                  : undefined
              }
            />
            <Metric
              label={t('stats.audioBitrate')}
              value={formatKbps(stats?.audio?.kbps ?? 0)}
            />
            {audioQualityLabel ? (
              <Metric label={t('stats.audioQuality')} value={audioQualityLabel} />
            ) : null}
          </>
        ) : null}
        {audio?.off ? (
          // A host with no loopback must not look like one with nobody
          // listening: name the state and keep the host's reason on hover.
          <Metric
            label={t('stats.audio')}
            value={t('stats.audioOff')}
            hint={audio.note || undefined}
          />
        ) : null}
        {clipboard ? (
          <Metric
            label={t('stats.clipboard')}
            value={
              clipboard.off
                ? t('stats.clipboardOff')
                : clipboard.richCapable
                  ? t('stats.clipboardValue', {
                      applied: clipboard.applied,
                      rich: clipboard.rich,
                    })
                  : t('stats.clipboardValuePlain', {
                      applied: clipboard.applied,
                    })
            }
            hint={
              clipboard.off
                ? clipboard.note || t('stats.clipboardOffHint')
                : `${t('stats.clipboardHint', {
                    large: clipboard.large,
                    plain: clipboard.plain,
                  })}${
                    clipboard.richCapable
                      ? ''
                      : ` · ${t('stats.clipboardNoRich')}`
                  }`
            }
          />
        ) : null}
        {clipboard && clipboard.outKnown && !clipboard.off ? (
          <Metric
            label={t('stats.clipboardOut')}
            value={
              clipboard.richCapable
                ? t('stats.clipboardOutValue', {
                    announced: clipboard.announced,
                    rich: clipboard.announcedRich,
                  })
                : t('stats.clipboardOutValuePlain', {
                    announced: clipboard.announced,
                  })
            }
            hint={t('stats.clipboardOutHint', {
              unrouted: clipboard.announcedUnrouted,
            })}
          />
        ) : null}
        {clipboard && clipboard.imageKnown && !clipboard.off ? (
          <Metric
            label={t('stats.clipboardImage')}
            value={t('stats.clipboardImageValue', {
              images: clipboard.images,
              withText: clipboard.imagesWithText,
            })}
            hint={t('stats.clipboardImageHint', {
              unrouted: clipboard.imagesUnrouted,
              tooLarge: clipboard.imagesTooLarge,
            })}
          />
        ) : null}
        {telegram ? (
          <Metric
            label={t('stats.telegram')}
            value={telegramValue}
            hint={telegramHint}
          />
        ) : null}
        {telegram &&
        telegramApproval &&
        telegramBindPhase(telegram) !== 'binding' ? (
          // Chat commands and inline buttons: an approval typed as /approve
          // and a stale button tap both land here instead of only in the log.
          <Metric
            label={t('stats.telegramApproval')}
            value={telegramApprovalValue}
            hint={t('stats.telegramApprovalHint')}
          />
        ) : null}
        {pipeline?.measured ? (
          // Encode cost is only meaningful once the window has a frame; a core
          // that has not measured yet hides the row instead of printing 0 ms.
          <Metric
            label={t('stats.encodeP95')}
            value={`${(pipeline.encode_p95_us / 1000).toFixed(1)} ms`}
          />
        ) : null}
        {pipeline?.measured && (pipeline.age_p95_us ?? 0) > 0 ? (
          // How long a frame waited between finishing capture and leaving the
          // host: encode and queue included. Hidden when the window sent
          // nothing, because a zero here would read as an instant send.
          <Metric
            label={t('stats.sendLatencyP95')}
            value={`${(pipeline.age_p95_us / 1000).toFixed(1)} ms`}
            hint={t('stats.sendLatencyHint')}
          />
        ) : null}
        {pipeline?.measured && (pipeline.grabs ?? 0) > 0 ? (
          <Metric
            label={t('stats.grabP95')}
            value={`${((pipeline.grab_p95_us ?? 0) / 1000).toFixed(1)} ms`}
            hint={t('stats.grabHint', {
              value: pipeline.grabs ?? 0,
              max: ((pipeline.grab_max_us ?? 0) / 1000).toFixed(1),
              skipped: pipeline.grab_skips ?? 0,
            })}
          />
        ) : null}
        {captureKeyframes ? (
          // Lifetime keyframe count over the frames the capture published:
          // the same two counters /api/stats.capture reports, so a stream
          // that keeps rebuilding keyframes is visible without the log.
          <Metric
            label={t('stats.keyframes')}
            value={`${captureKeyframes.keyframes}/${captureKeyframes.frames}`}
            hint={t('stats.keyframesHint', {
              frames: captureKeyframes.frames,
              keyframes: captureKeyframes.keyframes,
            })}
          />
        ) : null}
      </div>
      {display && display.count > 0 ? (
        <div
          className="mt-2 flex min-w-0 flex-wrap items-center gap-x-2 gap-y-1 border-t border-line-soft pt-2 text-[10px] text-muted"
          data-display-list=""
        >
          <span className="shrink-0">
            {t('stats.displays', { value: display.count })}
          </span>
          {display.items.map((monitor) => (
            <span
              key={monitor.index}
              className={
                monitor.current
                  ? 'shrink-0 font-medium tabular-nums text-ink'
                  : 'shrink-0 tabular-nums text-muted/80'
              }
              title={monitor.name}
              data-display-index={monitor.index}
              data-display-current={monitor.current ? '1' : '0'}
            >
              #{monitor.index} {monitor.width}×{monitor.height}
              {monitor.primary ? ` · ${t('stats.primary')}` : ''}
            </span>
          ))}
        </div>
      ) : null}
      {sessions.length > 0 ? (
        <div
          className="mt-2 space-y-1 border-t border-line-soft pt-2"
          data-session-list=""
        >
          {sessions.map((session) => {
            // Which carrier moves this viewer's control and file bytes, in
            // the same words the host console prints as `session
            // transport=...`. Its hover text names the fallback reason when
            // QUIC was offered but not used, so "why is this on ws" is
            // answered here and not only in the log.
            const carrier = sessionTransport(session.transport)
            const carrierHint = carrier
              ? carrier.quic
                ? t('stats.transportQuicHint', { label: carrier.label })
                : carrier.reason
                  ? t('stats.transportFallbackHint', {
                      label: carrier.label,
                      reason: t(`stats.transportReasons.${carrier.reason}`, {
                        defaultValue: carrier.reason,
                      }),
                    })
                  : t('stats.transportLabelHint', { label: carrier.label })
              : ''
            // Which channels this connection actually carries, and which ones
            // it asked for in hello but the host would not serve (the remote
            // terminal switch is off, the host runs without clipboard, …).
            // Same words and order as the full stats card, so a held-back
            // channel reads as refused rather than never requested.
            const grantedChannels = CHANNEL_ORDER.filter(
              (name) => session.channels?.[name],
            )
            const channelText =
              grantedChannels.length > 0
                ? grantedChannels
                    .map((name) => t(`stats.channels.${name}`))
                    .join(' · ')
                : t('stats.noChannels')
            const refusedChannels = session.channels_refused ?? []
            const refusedText =
              refusedChannels.length > 0
                ? t('stats.channelsRefused', {
                    names: refusedChannels
                      .map((name) => t(`stats.channels.${name}`))
                      .join(' · '),
                  })
                : ''
            // Which rung the host is encoding for this viewer and how many
            // bits per second it is receiving now, in the same words the full
            // stats card uses. A viewer on tiles (or a core that reports no
            // codec) hides the item instead of printing a placeholder.
            const stream = streamSummary(
              session.stream_codec,
              session.stream_kbps,
            )
            // What each media channel put on the wire for this viewer: video
            // frames and bytes, audio packets and bytes. A channel the
            // connection does not carry has nothing to count, and a core that
            // does not report the video totals hides that part instead of
            // printing a zero.
            const streamFrames = session.stream_frames
            const videoText =
              session.channels?.video && (streamFrames ?? 0) > 0
                ? t('stats.videoStream', {
                    frames: streamFrames,
                    bytes: trafficSize(session.stream_bytes ?? 0),
                  })
                : ''
            const audioText = session.channels?.audio
              ? `${t('stats.audioStream', {
                  packets: session.audio_packets,
                  bytes: trafficSize(session.audio_bytes),
                })}${
                  session.audio_kbps === undefined
                    ? ''
                    : session.audio_kbps > 0
                      ? ` · ${formatKbps(session.audio_kbps)}`
                      : ` · ${t('stats.audioSilent')}`
                }`
              : ''
            // What this viewer's transport had to sacrifice or is still
            // holding: dropped video frames, video bytes behind the bounded
            // writer, reliable-channel bytes behind a full write window. A
            // session with nothing waiting hides the whole line rather than
            // printing three zeros.
            const pressure = sessionPressureCounts(session)
            const pressureNote = sessionPressureNote(session)
            const pressureBacklog = Math.max(0, session.backlog_bytes ?? 0)
            const stale = sessionStale(session.viewer.age_ms)
            const dropTrend = sessionDropTrend(session)
            // Pictures the host sent that this viewer has not acknowledged
            // painting, against the window its paint cadence allows. Hidden
            // for viewers that do not send frame acknowledgements, before the
            // first ack and whenever nothing is unpainted.
            const ack = viewerAckView(session.viewer)
            // The viewer's measured acknowledgement cadence and how fresh its
            // newest ack is: the interval is what narrowed the window above,
            // and an ack older than 3 s is no longer held against the viewer.
            const cadence = viewerAckCadence(session.viewer)
            return (
              <div
                key={session.id}
                className="min-w-0"
                data-session-id={session.id}
              >
                <div className="flex min-w-0 items-center gap-1.5">
                <span className="shrink-0 tabular-nums text-muted">
                  #{session.id}
                </span>
                <span
                  className="min-w-0 flex-1 truncate text-ink"
                  title={session.intent}
                >
                  {session.intent || '—'}
                  {session.authenticated ? '' : ` · ${t('stats.pending')}`}
                </span>
                {carrier ? (
                  <span
                    className={`shrink-0 rounded border px-1 text-[10px] leading-4 tabular-nums ${
                      carrier.quic
                        ? 'border-accent/40 text-accent'
                        : 'border-line-soft text-muted'
                    }`}
                    title={carrierHint}
                    data-session-carrier={carrier.label}
                    data-session-carrier-kind={
                      carrier.quic ? 'quic' : 'fallback'
                    }
                  >
                    {carrier.label}
                  </span>
                ) : null}
                <span className="shrink-0 tabular-nums text-muted">
                  {session.viewer.paint_fps > 0
                    ? `${session.viewer.paint_fps.toFixed(0)} fps`
                    : '—'}
                </span>
                <button
                  type="button"
                  className="grid h-5 w-5 shrink-0 place-items-center rounded text-muted transition hover:bg-panel hover:text-ink disabled:opacity-40"
                  onClick={() => void kick(session.id)}
                  disabled={kicking !== null}
                  title={t('stats.kickHint')}
                  aria-label={t('stats.kick')}
                  data-kick={session.id}
                >
                  <X size={11} />
                </button>
                </div>
                <div className="mt-0.5 flex min-w-0 flex-wrap items-center gap-x-1.5 text-[10px] leading-4 text-muted/80">
                  <span
                    className="min-w-0 truncate"
                    data-session-channels={grantedChannels.join(',')}
                  >
                    {channelText}
                  </span>
                  {refusedText ? (
                    <span
                      className="min-w-0 truncate text-warn"
                      title={t('stats.channelsRefusedHint')}
                      data-session-refused={refusedChannels.join(',')}
                    >
                      {refusedText}
                    </span>
                  ) : null}
                  {stream ? (
                    <span
                      className="shrink-0 tabular-nums"
                      data-session-stream={`${streamCodecLabel(session.stream_codec)},${session.stream_kbps ?? ''}`}
                    >
                      {stream}
                    </span>
                  ) : null}
                  {videoText ? (
                    <span
                      className="shrink-0 tabular-nums"
                      data-session-video={`${streamFrames},${session.stream_bytes ?? 0}`}
                    >
                      {videoText}
                    </span>
                  ) : null}
                  {audioText ? (
                    <span
                      className="shrink-0 tabular-nums"
                      data-session-audio={`${session.audio_packets},${session.audio_bytes}`}
                    >
                      {audioText}
                    </span>
                  ) : null}
                  {session.viewer.age_ms > 0 ? (
                    <span
                      className="shrink-0 tabular-nums"
                      data-session-rtt={session.viewer.rtt_ms}
                    >
                      {t('stats.rtt', { value: session.viewer.rtt_ms })}
                    </span>
                  ) : (
                    // Same placeholder as the full stats card until this
                    // viewer sends its first health sample: an empty slot
                    // read as a missing row instead of a silent viewer.
                    <span className="shrink-0" data-session-noviewer="">
                      {t('stats.noViewer')}
                    </span>
                  )}
                  {session.viewer.age_ms > 0 && session.viewer.dropped > 0 ? (
                    // Frames this viewer reported dropping in its last
                    // health sample: the host sees the viewer falling
                    // behind even when the network looks healthy.
                    <span
                      className="shrink-0 tabular-nums"
                      data-session-viewer-dropped={session.viewer.dropped}
                    >
                      {t('stats.viewerDropped', {
                        value: session.viewer.dropped,
                      })}
                    </span>
                  ) : null}
                  {session.viewer.age_ms > 0 && session.viewer.rx_rate > 0 ? (
                    // Bytes per second this viewer reported receiving:
                    // the same number the host's own viewer= log line
                    // carries, in the units the media rows use.
                    <span
                      className="shrink-0 tabular-nums"
                      data-session-rx={session.viewer.rx_rate}
                    >
                      {t('stats.viewerRx', {
                        rate: trafficSize(session.viewer.rx_rate),
                      })}
                    </span>
                  ) : null}
                  {ack ? (
                    // Unpainted pictures against the acknowledgement window:
                    // reaching the window is when the host holds the next
                    // picture back, so that state is called out in warn.
                    <span
                      className={`shrink-0 tabular-nums ${
                        ack.held ? 'text-warn' : ''
                      }`}
                      title={t('stats.ackBacklogHint', {
                        inflight: ack.inflight,
                        window: ack.window,
                      })}
                      data-session-ack={`${ack.inflight}/${ack.window}`}
                      data-session-ack-held={ack.held ? '1' : '0'}
                    >
                      {t('stats.ackBacklog', {
                        inflight: ack.inflight,
                        window: ack.window,
                      })}
                    </span>
                  ) : null}
                  {cadence ? (
                    // Why the unpainted window is what it is: the averaged gap
                    // between painted-frame acknowledgements, and how fresh
                    // the newest one is. Warn once the ack is stale enough
                    // that the host stops holding sends on it.
                    <span
                      className={`shrink-0 tabular-nums ${
                        cadence.lapsed ? 'text-warn' : ''
                      }`}
                      title={t('stats.ackCadenceHint', {
                        interval: inputAgo(cadence.intervalMs),
                        age: inputAgo(cadence.ageMs),
                        window: cadence.window,
                      })}
                      data-session-ack-cadence={`${cadence.intervalMs},${cadence.ageMs}`}
                      data-session-ack-lapsed={cadence.lapsed ? '1' : '0'}
                    >
                      {t('stats.ackCadence', {
                        interval: inputAgo(cadence.intervalMs),
                        age: inputAgo(cadence.ageMs),
                      })}
                    </span>
                  ) : null}
                  {session.first_frame_ms > 0 ? (
                    <span
                      className="shrink-0 tabular-nums"
                      data-session-firstframe={session.first_frame_ms}
                    >
                      {t('stats.firstFrame', { value: session.first_frame_ms })}
                    </span>
                  ) : null}
                  {session.input_events > 0 ? (
                    <span
                      className="shrink-0 tabular-nums"
                      data-session-input={session.input_events}
                    >
                      {t('stats.inputActivity', {
                        events: session.input_events,
                        age: inputAgo(session.input_age_ms),
                      })}
                    </span>
                  ) : (
                    // Same placeholder as the full stats card while this viewer
                    // has not sent a single input event yet.
                    <span className="shrink-0" data-session-noinput="">
                      {t('stats.noInput')}
                    </span>
                  )}
                  {pressure ? (
                    <span
                      className="shrink-0 tabular-nums"
                      data-session-pressure={`${pressure.drops},${pressureBacklog},${pressure.control}`}
                    >
                      {t('stats.pressureCounts', {
                        drops: pressure.drops,
                        queue: pressure.queueKiB,
                        control: pressure.control,
                      })}
                    </span>
                  ) : null}
                  {dropTrend ? (
                    <span
                      className="shrink-0 tabular-nums"
                      data-session-drop-trend={
                        dropTrend === 'settled' ? 'settled' : String(dropTrend.rate)
                      }
                    >
                      {dropTrend === 'settled'
                        ? t('stats.dropSettled')
                        : t('stats.dropRate', { value: dropTrend.rate })}
                    </span>
                  ) : null}
                  {stale ? (
                    <span
                      className="shrink-0 text-warn"
                      data-session-stale=""
                    >
                      {t('stats.stale')}
                    </span>
                  ) : null}
                  {pressureNote ? (
                    <span
                      className="shrink-0 text-warn"
                      data-session-pressure-note={pressureNote.level}
                    >
                      {t(pressureNote.key, pressureNote.params)}
                    </span>
                  ) : null}
                </div>
              </div>
            )
          })}
        </div>
      ) : stats ? (
        // Same empty-state sentence as the full stats card: once a reading
        // has landed and lists nobody, say so instead of leaving the block
        // out, which looked like a failed poll.
        <div
          className="mt-2 border-t border-line-soft pt-2 text-[10px] text-muted/80"
          data-session-empty=""
        >
          {t('stats.noSessions')}
        </div>
      ) : null}
      <div className="mt-2 flex min-w-0 items-center gap-1.5 border-t border-line-soft pt-2 text-[10px] text-muted">
        <span className={`h-1.5 w-1.5 shrink-0 rounded-full ${statusDot}`} />
        <span className="shrink-0">{t('simple.statusServer')}</span>
        <span className="min-w-0 truncate">{statusText}</span>
      </div>
      {lastError ? (
        <div
          className="mt-1 flex min-w-0 items-baseline gap-1.5 text-[10px] text-danger/90"
          title={lastError}
        >
          <span className="shrink-0">{t('simple.lastError')}</span>
          <span className="min-w-0 flex-1 truncate">{lastError}</span>
        </div>
      ) : null}
    </section>
  )
}
