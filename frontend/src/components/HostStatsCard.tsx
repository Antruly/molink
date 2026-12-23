import { Activity, RefreshCw, X } from 'lucide-react'
import { useCallback, useEffect, useState } from 'react'
import { useTranslation } from 'react-i18next'
import {
  fetchHostStats,
  postKickSession,
  type HostStats,
  type HostStatsSession,
} from '../lib/api'
import {
  audioFormatText,
  audioVerdict,
  statsAudioQuality,
} from '../lib/audio-stats'
import { captureChipHint, captureKeyframesView, capturePathView } from '../lib/capture-stats'
import { clipboardVerdict } from '../lib/clipboard-stats'
import { inputVerdict } from '../lib/input-stats'
import {
  sessionDropTrend,
  sessionPressure,
  sessionPressureNote,
  sessionStale,
} from '../lib/host-congestion'
import {
  formatKbps,
  inputAgo,
  memorySize,
  streamSummary,
  trafficSize,
  uptimeSpan,
} from '../lib/host-stream'
import {
  telegramApprovalCounts,
  telegramBindPhase,
  telegramEventDelivery,
  telegramEventLabelKey,
  telegramEvents,
} from '../lib/telegram-stats'
import { sessionTransport } from '../lib/transport-stats'
import { viewerAckCadence, viewerAckView } from '../lib/viewer-ack'
import { useAppStore } from '../store/app'

function percent(ratio: number): string {
  if (!Number.isFinite(ratio) || ratio <= 0) return '0%'
  return `${(ratio * 100).toFixed(ratio >= 0.1 ? 0 : 1)}%`
}

/// Output format the audio hub hands to viewers, e.g. "24 kHz · mono". The
/// panel polls this so a host that silently fell back to no loopback, or one
/// whose quality changed, is visible without reading the log.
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
    <div className="min-w-0" title={hint} data-metric={label}>
      <div className="text-[10px] uppercase tracking-[0.12em] text-muted">
        {label}
      </div>
      <div className="mt-0.5 truncate text-[13px] font-medium tabular-nums text-ink">
        {value}
      </div>
    </div>
  )
}

/// A loopback-only overview of what the host is actually doing: capture and
/// encode rates, wire bitrate, dropped frames, and one line per session with
/// the viewer's own reported numbers. Older cores without `/api/stats` make
/// the card disappear instead of showing an error.
export function HostStatsCard() {
  const { t } = useTranslation()
  const localMode = useAppStore((state) => state.localMode)
  const token = useAppStore((state) => state.token)
  const [stats, setStats] = useState<HostStats | null>(null)
  const [missing, setMissing] = useState(false)
  const [kicking, setKicking] = useState<number | null>(null)

  const load = useCallback(async () => {
    if (!token) return
    try {
      const next = await fetchHostStats(token)
      setStats(next)
      setMissing(false)
    } catch {
      // A core that predates the endpoint answers 404; treat it as absent.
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

  const kick = async (id: number) => {
    if (!token || kicking !== null) return
    setKicking(id)
    try {
      await postKickSession(token, id)
    } catch {
      // The next poll shows whether it is still there; a failed kick needs no
      // separate banner, the row stays as it was.
    } finally {
      setKicking(null)
      void load()
    }
  }

  const channelNames = (session: HostStatsSession): string => {
    const channels = session.channels
    const labels = (
      ['video', 'audio', 'input', 'clipboard', 'files', 'chat', 'terminal'] as const
    )
      .filter((name) => channels[name])
      .map((name) => t(`stats.channels.${name}`))
    return labels.length > 0 ? labels.join(' · ') : t('stats.noChannels')
  }

  const { pipeline, totals, capture, display } = stats
  // Same three answers the host's own log lines carry: how many copies landed,
  // how many kept their formatting, and why the rest lost it.
  const clipboard = clipboardVerdict(stats.clipboard)
  const audio = audioVerdict(stats.audio)
  const audioQuality = statsAudioQuality(stats.audio?.quality)
  const audioQualityLabel =
    audioQuality === 'high'
      ? t('stats.audioQualityHigh')
      : audioQuality === 'low'
        ? t('stats.audioQualityLow')
        : audioQuality === 'balanced'
          ? t('stats.audioQualityBalanced')
          : ''
  const hostInput = inputVerdict(stats.input)
  // The capture backend line says the same words as the home page's screen
  // chip: the real grabber's name, or why the host is on synthetic frames.
  const captureHintInfo = captureChipHint(capture)
  const captureHint =
    captureHintInfo === null
      ? undefined
      : captureHintInfo.kind === 'backend'
        ? t('session.captureBackendHint', { backend: captureHintInfo.value })
        : captureHintInfo.value
  const capturePath = capturePathView(capture)
  const telegramApproval = telegramApprovalCounts(stats.telegram)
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
  // Lifetime keyframe count over the frames the capture published, the same
  // pair /api/stats.capture reports; hidden on cores without the counters.
  const captureKeyframes = captureKeyframesView(capture)
  return (
    <div className="rounded-xl border border-line bg-panel/50 px-4 py-3">
      <div className="flex flex-wrap items-center gap-2">
        <Activity size={18} className="shrink-0 text-accent" />
        <span className="text-[13px] font-medium text-ink">
          {t('stats.title')}
        </span>
        <span className={pipeline.measured ? 'chip chip-on' : 'chip'}>
          {pipeline.measured ? t('stats.live') : t('stats.idle')}
        </span>
        <span className="text-[10px] text-muted/80">
          {t('stats.uptime', { value: uptimeSpan(totals.uptime_ms) })}
        </span>
        <button
          type="button"
          className="btn btn-quiet ml-auto h-8 w-8 !px-0"
          onClick={() => void load()}
          title={t('service.refresh')}
          aria-label={t('service.refresh')}
        >
          <RefreshCw size={12} />
        </button>
      </div>

      <div className="mt-3 grid grid-cols-2 gap-x-4 gap-y-2">
        <Metric
          label={t('stats.capture')}
          value={pipeline.measured ? `${pipeline.capture_fps.toFixed(1)} fps` : '—'}
        />
        <Metric
          label={t('stats.encode')}
          value={pipeline.measured ? `${pipeline.encode_fps.toFixed(1)} fps` : '—'}
        />
        {pipeline.since_frame_ms !== undefined ? (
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
        {pipeline.state ? (
          // The ages need thresholds to become an answer; the host applies
          // them once and every surface prints the same verdict.
          <Metric
            label={t('stats.liveness')}
            value={t(`stats.livenessState.${pipeline.state}`)}
            hint={t('stats.livenessHint')}
          />
        ) : null}
        <Metric label={t('stats.bitrate')} value={formatKbps(pipeline.kbps)} />
        <Metric
          label={t('stats.dropped')}
          value={`${percent(pipeline.drop_ratio)} (${pipeline.dropped})`}
        />
        <Metric
          label={t('stats.sessions')}
          value={`${totals.authenticated_sessions}/${totals.sessions}`}
        />
        <Metric label={t('stats.queue')} value={String(pipeline.queue_depth)} />
        <Metric
          label={t('stats.memory')}
          value={memorySize(totals.rss_bytes)}
          hint={
            (totals.rss_peak_bytes ?? 0) > 0
              ? t('stats.memoryHint', {
                  peak: memorySize(totals.rss_peak_bytes ?? 0),
                })
              : undefined
          }
        />
        <Metric
          label={t('stats.cpu')}
          value={
            totals.cpu_measured
              ? `${totals.cpu_percent.toFixed(0)}%`
              : '—'
          }
        />
        {capture ? (
          <Metric
            label={t('stats.backend')}
            value={`${capture.backend}${capture.running ? '' : ` (${t('stats.stopped')})`}`}
            hint={captureHint}
          />
        ) : null}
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
          // Which backend turns this phone's input into host events. A
          // backend that exists but cannot reach the desktop says so here
          // instead of looking like lost packets.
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
                stats.audio?.sample_rate ?? 0,
                stats.audio?.channels ?? 0,
                t('stats.mono'),
                t('stats.stereo'),
              )} · ${t('stats.listeners', { value: stats.audio?.listeners ?? 0 })}`}
              hint={
                audio.backend
                  ? t('stats.audioBackendHint', { backend: audio.backend })
                  : undefined
              }
            />
            <Metric
              label={t('stats.audioBitrate')}
              value={formatKbps(stats.audio?.kbps ?? 0)}
            />
            {audioQualityLabel ? (
              // Which profile the hub is encoding at; the row above shows the
              // resulting format, so a profile the core did not report hides
              // instead of being guessed as the default.
              <Metric
                label={t('stats.audioQuality')}
                value={audioQualityLabel}
              />
            ) : null}
          </>
        ) : null}
        {audio?.off ? (
          // Without this row a host with no loopback looks like one that simply
          // has nobody listening. The note is the same reason /healthz carries,
          // e.g. no sound server or no default output to record.
          <Metric
            label={t('stats.audio')}
            value={t('stats.audioOff')}
            hint={audio.note || undefined}
          />
        ) : null}
        {clipboard ? (
          // A clipboard that lost its formatting is otherwise invisible: the
          // text arrives, the paste looks right until a heading is gone. The
          // numbers name the reason, and a backend that cannot publish html at
          // all says so before the first copy.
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
          // The other direction: a copy made on this host and offered to the
          // viewers. Without this row a screenshot or a file copy looked like
          // it never left, because only text copies are in the total above.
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
          // Pictures take the pull channel, so a connected viewer that cannot
          // pull receives nothing while the rows above still look healthy.
          // This row is the only place that says why the screenshot never
          // arrived.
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
        {stats.telegram?.enabled ? (
          <Metric
            label={t('stats.telegram')}
            value={
              telegramBindPhase(stats.telegram) === 'binding'
                ? t('stats.telegramBinding')
                : t('stats.telegramValue', {
                    sent: stats.telegram.sent ?? 0,
                    failed: stats.telegram.failed ?? 0,
                  })
            }
            hint={(() => {
              const delivery = telegramEventDelivery(stats.telegram)
              const subscribed = t('stats.telegramHint', {
                events:
                  telegramEvents(stats.telegram)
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
            })()}
          />
        ) : null}
        {stats.telegram?.enabled &&
        telegramApproval &&
        telegramBindPhase(stats.telegram) !== 'binding' ? (
          // What the chat's /approve, /deny and inline buttons actually did:
          // a stale button press names itself here instead of vanishing into
          // the host log. Hidden while binding (nothing to approve yet) and on
          // cores that do not report these counters.
          <Metric
            label={t('stats.telegramApproval')}
            value={telegramApprovalValue}
            hint={t('stats.telegramApprovalHint')}
          />
        ) : null}
        {stats.pipeline.measured ? (
          <Metric
            label={t('stats.encodeP95')}
            value={`${(pipeline.encode_p95_us / 1000).toFixed(1)} ms`}
          />
        ) : null}
        {stats.pipeline.measured && (pipeline.age_p95_us ?? 0) > 0 ? (
          // Capture-complete to send, the same reading the summary card
          // shows; a window that sent nothing hides the row.
          <Metric
            label={t('stats.sendLatencyP95')}
            value={`${(pipeline.age_p95_us / 1000).toFixed(1)} ms`}
            hint={t('stats.sendLatencyHint')}
          />
        ) : null}
        {stats.pipeline.measured && (pipeline.grabs ?? 0) > 0 ? (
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
          // How often the capture rebuilt a keyframe since start: the same
          // reading the summary card prints, from the same host counters.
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

      {/* Monitors are host-wide: the highlighted one is what every viewer
          sees right now. The list is only rendered when the capture backend
          actually enumerates displays, so an empty list stays a dash rather
          than a fabricated single screen. */}
      {display && display.count > 0 ? (
        <div className="mt-2 flex flex-wrap items-center gap-x-3 gap-y-1 text-[11px] text-muted">
          <span>{t('stats.displays', { value: display.count })}</span>
          {display.items.map((monitor) => (
            <span
              key={monitor.index}
              title={monitor.name}
              className={
                monitor.current
                  ? 'font-medium tabular-nums text-ink'
                  : 'tabular-nums text-muted/80'
              }
            >
              #{monitor.index} {monitor.width}×{monitor.height}
              {monitor.primary ? ` · ${t('stats.primary')}` : ''}
            </span>
          ))}
        </div>
      ) : null}

      {stats.sessions.length > 0 ? (
        <div className="mt-3 space-y-1 border-t border-line/70 pt-2">
          {stats.sessions.map((session) => {
            const stale = sessionStale(session.viewer.age_ms)
            const pressure = sessionPressure(session)
            const pressureNote = sessionPressureNote(session)
            const trend = sessionDropTrend(session)
            // Unpainted pictures against the window this viewer's paint
            // cadence allows; null when the viewer sends no acks or is caught up.
            const ack = viewerAckView(session.viewer)
            // The averaged gap between this viewer's acknowledgements and how
            // fresh the newest one is: what narrowed its window, and whether
            // the ack is still young enough to hold sends back.
            const cadence = viewerAckCadence(session.viewer)
            // Which rung the host is actually encoding for this viewer, and
            // what it is receiving now. Two viewers can sit on different
            // codecs, so this is per session.
            const stream = streamSummary(session.stream_codec, session.stream_kbps)
            // Carrier of this viewer's control/file bytes, in the same words
            // the host console prints as `session transport=...`. Its hover
            // text names the fallback reason when QUIC was not used.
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
            return (
              <div
                key={session.id}
                className="flex flex-wrap items-center gap-x-3 gap-y-1 text-[11px] text-muted"
              >
                <span className="font-medium tabular-nums text-ink">
                  #{session.id}
                </span>
                <span className="truncate">
                  {session.intent || '—'}
                  {session.authenticated ? '' : ` · ${t('stats.pending')}`}
                </span>
                <span className="truncate text-muted/80">
                  {channelNames(session)}
                </span>
                {session.channels_refused && session.channels_refused.length > 0 ? (
                  <span
                    className="truncate text-warn"
                    title={t('stats.channelsRefusedHint')}
                  >
                    {t('stats.channelsRefused', {
                      names: session.channels_refused
                        .map((name) => t(`stats.channels.${name}`))
                        .join(' · '),
                    })}
                  </span>
                ) : null}
                {stream ? (
                  <span className="tabular-nums text-muted/80">{stream}</span>
                ) : null}
                {carrier ? (
                  <span
                    className={carrier.quic ? 'chip chip-on' : 'chip'}
                    title={carrierHint}
                  >
                    {carrier.label}
                  </span>
                ) : null}
                <span className="ml-auto tabular-nums">
                  {session.viewer.paint_fps > 0
                    ? `${session.viewer.paint_fps.toFixed(0)} fps`
                    : '—'}
                  {' · '}
                  {session.viewer.age_ms > 0
                    ? t('stats.rtt', { value: session.viewer.rtt_ms })
                    : t('stats.noViewer')}
                  {session.viewer.age_ms > 0 && session.viewer.dropped > 0
                    ? ` · ${t('stats.viewerDropped', {
                        value: session.viewer.dropped,
                      })}`
                    : ''}
                  {session.viewer.age_ms > 0 && session.viewer.rx_rate > 0
                    ? ` · ${t('stats.viewerRx', {
                        rate: trafficSize(session.viewer.rx_rate),
                      })}`
                    : ''}
                  {ack
                    ? ` · ${t('stats.ackBacklog', {
                        inflight: ack.inflight,
                        window: ack.window,
                      })}`
                    : ''}
                  {cadence ? (
                    <>
                      {' · '}
                      <span
                        className={cadence.lapsed ? 'text-warn' : ''}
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
                    </>
                  ) : null}
                  {session.first_frame_ms > 0
                    ? ` · ${t('stats.firstFrame', { value: session.first_frame_ms })}`
                    : ''}
                  {session.channels.audio
                    ? ` · ${t('stats.audioStream', {
                        packets: session.audio_packets,
                        bytes: trafficSize(session.audio_bytes),
                      })}${
                        session.audio_kbps === undefined
                          ? ''
                          : session.audio_kbps > 0
                            ? ` · ${formatKbps(session.audio_kbps)}`
                            : ` · ${t('stats.audioSilent')}`
                      }`
                    : ''}
                  {session.input_events > 0
                    ? ` · ${t('stats.inputAge', {
                        value: inputAgo(session.input_age_ms),
                      })}`
                    : ` · ${t('stats.noInput')}`}
                  {stale ? ` · ${t('stats.stale')}` : ''}
                  {pressureNote ? (
                    <span className="text-warn">
                      {' · '}
                      {t(pressureNote.key, pressureNote.params)}
                    </span>
                  ) : null}
                </span>
                <button
                  type="button"
                  onClick={() => void kick(session.id)}
                  disabled={kicking !== null}
                  className="btn btn-quiet h-5 w-5 !px-0"
                  title={t('stats.kickHint')}
                  aria-label={t('stats.kick')}
                >
                  <X size={11} />
                </button>
                {pressure !== 'ok' || (session.egress_drops ?? 0) > 0 ? (
                  <div className="w-full pl-6 text-[10px] tabular-nums text-muted/80">
                    {t('stats.pressureCounts', {
                      drops: session.egress_drops ?? 0,
                      queue: Math.round((session.backlog_bytes ?? 0) / 1024),
                      control: session.control_backlog_bytes ?? 0,
                    })}
                    {trend === null
                      ? null
                      : trend === 'settled'
                        ? ` · ${t('stats.dropSettled')}`
                        : ` · ${t('stats.dropRate', { value: trend.rate })}`}
                  </div>
                ) : null}
              </div>
            )
          })}
        </div>
      ) : (
        <div className="mt-2 text-[11px] text-muted/80">
          {t('stats.noSessions')}
        </div>
      )}
    </div>
  )
}
