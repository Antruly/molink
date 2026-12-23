#!/usr/bin/env python3
"""End-to-end proof that the host page's live status card can kick a viewer.

`tools/session_kick_probe.py` covers `POST /api/sessions/kick` and the closing
handshake at the wire, and the full stats card used to carry one row per
session with a disconnect button. The simplified home page (0.12.540) mounts
`components/simple/HostStatsSummary.tsx` instead; that card only counted
sessions (`会话（认证/全部）`), so the host had no way to see who was connected
or to end one viewer's connection from the UI after a redesign, and the API
probe could not tell.

This probe starts a real host, opens the real web UI in headless Chrome, then
connects a protocol viewer from the same host:

  * a fresh host shows no session rows in the live status card, printing the
    full card's `当前没有连接。` line in their place, and drops that line once a
    viewer connects;
  * the viewer shows up as one `[data-session-id]` row whose text names its
    intent and whose disconnect button is labelled `断开此会话`;
  * that row also carries the viewer's carrier label (`ws`, `quic`, …)
    matching `/api/stats.sessions[].transport.label`, with the host's own
    fallback reason in its hover text;
  * that row also lists the channels this connection carries (in the host's own
    order and words) and names the channels the viewer asked for in hello
    but the host refused (the host runs without clipboard), matching
    `/api/stats.sessions[].channels` and `.channels_refused`;
  * that row counts what the media channels put on the wire — the video
    stream frames and bytes this viewer received, and the audio packets and
    bytes when hello asked for the audio channel — in the same units as
    `/api/stats`, and hides a channel the connection does not carry;
  * that row prints the viewer's reported round-trip time once a health sample
    exists (showing the full card's `暂无客户端上报` placeholder before that)
    and the host's first-frame latency once a frame was sent, matching
    `/api/stats`;
  * that row prints the viewer's reported receive rate (`接收 N KiB/s`),
    hides a zero drop count, then names the frames the viewer dropped
    (`查看端丢弃 N 帧`) and follows the new rate once a sample reports them,
    matching `/api/stats.sessions[].viewer.rx_rate` and `.dropped`;
  * that row prints the pictures sent but not yet painted against the
    viewer's acknowledgement window (`未涂帧 N/M`) when the viewer
    acknowledges frames, marks it when the window is reached, and hides it for
    a viewer that sends no acknowledgements or has nothing unpainted;
  * that row also names the measured acknowledgement cadence
    (`确认间隔 130 ms · 上次确认 120 ms 前`), marks it lapsed once the newest
    ack is older than the host's 3 s stale window, explains on hover how the
    interval narrows the window, and hides it before two acknowledgements;
  * that row counts the input events this viewer sent and how long ago the
    last one arrived, showing the full card's `暂无输入` placeholder while no
    event has arrived yet;
  * that row prints the transport's three pressure counts (dropped frames,
    queued video bytes, queued control bytes) when `/api/stats` reports any
    of them non-zero, and hides the line when all three are zero;
  * that row also prints the full card's one-line pressure verdict for the
    highest-ranked problem (`每分钟丢 N 帧` / `已丢弃 N 帧`, `控制通道排队 N 字节`,
    `画面排队 N KiB`) and prints none while the session is healthy;
  * that row also narrates the host's windowed drop rate next to those counts
    (`N 帧/分` while frames are still being lost, `当前不再丢帧` once the
    lifetime count is non-zero and the window reads zero) and marks the viewer
    `数据过期` once its last health sample is older than six seconds, matching
    `/api/stats.sessions[].viewer.age_ms`;
  * that row names the stream rung the host is encoding for this viewer and
    the bits per second it receives now, matching `/api/stats.stream_codec`
    and `stream_kbps`, and stays silent on tiles;
  * the card's capture backend row names the grabber (marked stopped when
    `/api/stats.capture.running` is false) and carries the home screen chip's
    hover text: the backend name, or the host's reason on a synthetic fallback,
    matching `/api/stats.capture`;
  * the card's input backend row names the injector, marked ` (不可用)` when
    `/api/stats.input.available` is not true, with the host's own reason on
    hover, and disappears on a core without the block;
  * the card's capture liveness rows print the last frame age and the host's
    own capture-state word, with the shared hover hint, matching
    `/api/stats.pipeline.since_frame_ms` and `.state`, and stay hidden on a
    core that reports neither;
  * the card header carries the full card's live/idle chip (`采集中` / `空闲`)
    matching `/api/stats.pipeline.measured`, so a host that has not measured a
    capture window yet reads as idle instead of looking like a stalled one;
  * the card's loopback audio rows name the hub format, listeners, bitrate and
    quality profile when available (or the host's reason when down), matching
    `/api/stats.audio`, and stay hidden on a core without the block;
  * the card's capture diagnostic rows name how the host notices change
    (damage watch / timer polling / DXGI), its encode P95 — and its grab P95
    when the source timed screen reads — matching `/api/stats`, hiding the
    rows the host cannot answer;
  * the card's keyframes row prints the host's lifetime pair
    `keyframes/frames` from `/api/stats.capture`, with both numbers repeated
    on hover, and disappears on a core without the counters or a host that
    has published no frame yet;
  * the card's overall load rows name the capture queue depth and the host
    memory peak since start on hover, matching `/api/stats.pipeline.queue_depth`
    and `/api/stats.totals.rss_peak_bytes`, hiding the queue row on a core
    that does not report it;
  * the card's uptime row prints how long the host process has been up in the
    same words as the full stats card, matching `/api/stats.totals.uptime_ms`,
    and disappears on a core that does not report it;
  * clicking that button kicks the viewer: its socket closes with policy
    1008 and reason `kicked by host`, the row disappears from the page and
    the session leaves `/api/stats`;
  * the host diagnostic log records one `session.kick` line, so the page
    really went through the loopback kick endpoint.

Usage:
  python3 tools/session_kick_page_probe.py --core backend/build/molink-core \\
      --web-root frontend/dist
  python3 tools/session_kick_page_probe.py --self-test
"""

from __future__ import annotations

import argparse
import asyncio
import json
import math
import os
import re
import subprocess
import sys
import tempfile
import time
import urllib.request
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))

try:
    import websockets
    from websockets.exceptions import ConnectionClosed
except ImportError:  # pragma: no cover - dependency hint
    sys.exit("session_kick_page_probe needs the 'websockets' package")

from drag_probe import (  # noqa: E402 - sys.path above
    Cdp,
    Core,
    find_chrome,
    host_log_lines,
    wait_for,
)

CODE = "kickpage0c0ffee5a5a5a5a5"
# Declares its channel set so the host's gates have something to refuse: the
# probe host runs with `--no-clipboard`, so clipboard is asked for but not
# granted and must show up as a refused channel on the row.
HELLO = {
    "type": "hello",
    "name": "kick-probe",
    "intent": "desktop",
    "vp9_stream": True,
    "video_push": True,
    "capabilities": {"channels": ["video", "input", "files", "clipboard"]},
}
KICK_LABEL = "断开此会话"
STALE_TEXT = "数据过期"
DROP_SETTLED_TEXT = "当前不再丢帧"
# The full card's one-line pressure verdict templates, matching
# `stats.pressureDropRate` / `pressureDrops` / `pressureControl` /
# `pressureQueue` in zh-CN.json, and the backlog threshold above which a
# video queue counts as pressure (`BACKLOG_WARN_BYTES`).
PRESSURE_DROP_RATE_TEXT = "每分钟丢 {value} 帧"
PRESSURE_DROPS_TEXT = "已丢弃 {value} 帧"
PRESSURE_CONTROL_TEXT = "控制通道排队 {value} 字节"
PRESSURE_QUEUE_TEXT = "画面排队 {value} KiB"
PRESSURE_BACKLOG_WARN_BYTES = 512 * 1024
STALE_AGE_MS = 6000

# The host channel vocabulary in protocol order and its zh-CN label in the
# card, matching frontend/src/locales/zh-CN.json `stats.channels.*`.
CHANNEL_ORDER = ("video", "audio", "input", "clipboard", "files", "chat",
                 "terminal")
CHANNEL_LABELS = {
    "video": "画面",
    "audio": "音频",
    "input": "输入",
    "clipboard": "剪贴板",
    "files": "文件",
    "chat": "聊天",
    "terminal": "终端",
}
CHANNELS_REFUSED_HINT = "对端在 hello 里请求了这些通道，但宿主没有提供"

HOME_READY_JS = (
    "document.readyState === 'complete' &&"
    " document.querySelector('button[aria-label=\"偏好设置\"]') !== null"
)

ROWS_JS = r"""(() => {
  return [...document.querySelectorAll('[data-session-id]')].map((row) => {
    const button = row.querySelector('[data-kick]');
    const badge = row.querySelector('[data-session-carrier]');
    const channels = row.querySelector('[data-session-channels]');
    const refused = row.querySelector('[data-session-refused]');
    const video = row.querySelector('[data-session-video]');
    const audio = row.querySelector('[data-session-audio]');
    const rtt = row.querySelector('[data-session-rtt]');
    const noViewer = row.querySelector('[data-session-noviewer]');
    const viewerDropped = row.querySelector('[data-session-viewer-dropped]');
    const rx = row.querySelector('[data-session-rx]');
    const firstFrame = row.querySelector('[data-session-firstframe]');
    const input = row.querySelector('[data-session-input]');
    const noInput = row.querySelector('[data-session-noinput]');
    const pressure = row.querySelector('[data-session-pressure]');
    const pressureNote = row.querySelector('[data-session-pressure-note]');
    const dropTrend = row.querySelector('[data-session-drop-trend]');
    const stale = row.querySelector('[data-session-stale]');
    const ack = row.querySelector('[data-session-ack]');
    const cadence = row.querySelector('[data-session-ack-cadence]');
    const stream = row.querySelector('[data-session-stream]');
    return {
      id: row.getAttribute('data-session-id'),
      text: (row.textContent || '').trim(),
      kickLabel: button ? (button.getAttribute('aria-label') || '') : null,
      kickId: button ? button.getAttribute('data-kick') : null,
      carrier: badge ? badge.getAttribute('data-session-carrier') : null,
      carrierKind: badge ? badge.getAttribute('data-session-carrier-kind') : null,
      carrierTitle: badge ? (badge.getAttribute('title') || '') : '',
      channels: channels
        ? (channels.getAttribute('data-session-channels') || '')
        : null,
      channelsText: channels ? (channels.textContent || '').trim() : '',
      refused: refused
        ? (refused.getAttribute('data-session-refused') || '')
        : null,
      refusedText: refused ? (refused.textContent || '').trim() : '',
      refusedTitle: refused ? (refused.getAttribute('title') || '') : '',
      video: video ? (video.getAttribute('data-session-video') || '') : null,
      videoText: video ? (video.textContent || '').trim() : '',
      audio: audio ? (audio.getAttribute('data-session-audio') || '') : null,
      audioText: audio ? (audio.textContent || '').trim() : '',
      rtt: rtt ? (rtt.getAttribute('data-session-rtt') || '') : null,
      rttText: rtt ? (rtt.textContent || '').trim() : '',
      noViewer: noViewer !== null,
      noViewerText: noViewer ? (noViewer.textContent || '').trim() : '',
      viewerDropped: viewerDropped
        ? (viewerDropped.getAttribute('data-session-viewer-dropped') || '')
        : null,
      viewerDroppedText: viewerDropped
        ? (viewerDropped.textContent || '').trim()
        : '',
      rx: rx ? (rx.getAttribute('data-session-rx') || '') : null,
      rxText: rx ? (rx.textContent || '').trim() : '',
      firstFrame: firstFrame
        ? (firstFrame.getAttribute('data-session-firstframe') || '')
        : null,
      firstFrameText: firstFrame
        ? (firstFrame.textContent || '').trim()
        : '',
      input: input ? (input.getAttribute('data-session-input') || '') : null,
      inputText: input ? (input.textContent || '').trim() : '',
      noInput: noInput !== null,
      noInputText: noInput ? (noInput.textContent || '').trim() : '',
      pressure: pressure
        ? (pressure.getAttribute('data-session-pressure') || '')
        : null,
      pressureText: pressure ? (pressure.textContent || '').trim() : '',
      pressureNote: pressureNote
        ? (pressureNote.getAttribute('data-session-pressure-note') || '')
        : null,
      pressureNoteText: pressureNote
        ? (pressureNote.textContent || '').trim()
        : '',
      dropTrend: dropTrend
        ? (dropTrend.getAttribute('data-session-drop-trend') || '')
        : null,
      dropTrendText: dropTrend ? (dropTrend.textContent || '').trim() : '',
      stale: stale !== null,
      staleText: stale ? (stale.textContent || '').trim() : '',
      ack: ack ? (ack.getAttribute('data-session-ack') || '') : null,
      ackText: ack ? (ack.textContent || '').trim() : '',
      ackTitle: ack ? (ack.getAttribute('title') || '') : '',
      ackHeld: ack ? ack.getAttribute('data-session-ack-held') : null,
      cadence: cadence
        ? (cadence.getAttribute('data-session-ack-cadence') || '')
        : null,
      cadenceText: cadence ? (cadence.textContent || '').trim() : '',
      cadenceTitle: cadence ? (cadence.getAttribute('title') || '') : '',
      cadenceLapsed: cadence
        ? cadence.getAttribute('data-session-ack-lapsed')
        : null,
      stream: stream ? (stream.getAttribute('data-session-stream') || '') : null,
      streamText: stream ? (stream.textContent || '').trim() : '',
    };
  });
})()"""

EMPTY_JS = r"""(() => {
  const node = document.querySelector('[data-session-empty]');
  return {
    present: node !== null,
    text: node ? (node.textContent || '').trim() : '',
    rows: document.querySelectorAll('[data-session-id]').length,
  };
})()"""

METRICS_JS = r"""(() => {
  const metrics = {};
  for (const node of document.querySelectorAll('[data-metric]')) {
    const label = node.getAttribute('data-metric') || '';
    const value = node.querySelector('span:last-child');
    metrics[label] = {
      value: value ? (value.textContent || '').trim() : '',
      title: value ? (value.getAttribute('title') || '') : '',
    };
  }
  return metrics;
})()"""

LIVE_JS = r"""(() => {
  const node = document.querySelector('[data-live-state]');
  return {
    present: node !== null,
    state: node ? (node.getAttribute('data-live-state') || '') : '',
    text: node ? (node.textContent || '').trim() : '',
  };
})()"""

# Rewrites the page's own `/api/stats` poll to inject one session's pressure
# numbers, so the live page renders the positive path of the verdict line
# (a quiet loopback viewer never loses frames). Fields set to null are removed
# from the session object, so a core that does not report a windowed drop rate
# can be modelled too. Cleared by setting `override = null`.
PRESSURE_INJECT_JS = r"""(() => {
  if (!window.__molinkProbeFetch) {
    const real = window.fetch.bind(window);
    window.__molinkProbeFetch = { real, override: null };
    window.fetch = async (input, init) => {
      const res = await real(input, init);
      const spec = window.__molinkProbeFetch.override;
      const url = typeof input === 'string' ? input : ((input && input.url) || '');
      if (!spec || !url.endsWith('/api/stats')) return res;
      const data = await res.json();
      if (Array.isArray(data.sessions)) {
        data.sessions = data.sessions.map((session) => {
          if (String(session.id) !== String(spec.id)) return session;
          const next = { ...session };
          for (const [key, value] of Object.entries(spec.fields)) {
            if (value === null) delete next[key];
            else next[key] = value;
          }
          return next;
        });
      }
      return new Response(JSON.stringify(data), {
        status: res.status,
        headers: { 'Content-Type': 'application/json' },
      });
    };
  }
  return true;
})()"""

# The zh-CN labels and hover text of the two capture liveness rows, matching
# `stats.frameAge`, `stats.liveness` and `stats.livenessHint` in zh-CN.json.
FRAME_AGE_LABEL = "最后一帧"
LIVENESS_LABEL = "采集状态"
LIVENESS_LABELS = {
    "live": "出帧中",
    "idle": "静止",
    "paused": "无观众",
    "stalled": "读屏停了",
    "unknown": "启动中",
}
LIVENESS_HINT = (
    "由上面两个年龄判定：「静止」表示读屏还在继续、只是画面没变；"
    "「读屏停了」表示有人在看而读取已经停了；「无观众」表示采集线程按设计休眠。"
)
# The card polls every two seconds, so a reading may lag the host's own clock
# by one poll plus scheduling; anything further is a disagreement.
FRAME_AGE_WINDOW_MS = 4000

# The zh-CN labels and wording of the loopback audio rows, matching
# `stats.audio`, `stats.audioBitrate`, `stats.audioQuality`, `stats.audioOff`,
# `stats.listeners`, `stats.audioBackendHint`, `stats.mono` / `stats.stereo`
# and `stats.audioQuality*` in zh-CN.json.
AUDIO_LABEL = "音频"
AUDIO_BITRATE_LABEL = "音频码率"
AUDIO_QUALITY_LABEL = "音频质量"
AUDIO_OFF = "未启用"
AUDIO_BACKEND_PREFIX = "回环音频后端："
AUDIO_QUALITY_LABELS = {
    "high": "高",
    "balanced": "均衡",
    "low": "低",
}
AUDIO_MONO = "单声道"
AUDIO_STEREO = "立体声"
AUDIO_LISTENERS_SUFFIX = " 路收听"

# The zh-CN labels and wording of the capture diagnostic rows, matching
# `stats.capturePath`, `stats.damageWatch`, `stats.timerPoll`,
# `stats.dxgiRects`, `stats.capturePathHint`, `stats.capturePathHintDxgi`,
# `stats.capturePathSpread`, `stats.encodeP95`, `stats.grabP95` and
# `stats.grabHint` in zh-CN.json.
CAPTURE_PATH_LABEL = "变化来源"
CAPTURE_PATH_VALUES = {
    "xcb": "damage 订阅",
    "timer-only": "定时采样",
    "dxgi": "DXGI 脏矩形",
}
CAPTURE_PATH_HINT = (
    "整屏读 {full} 次，局部读 {rect} 次；上一帧比较了 {scan}/{total} 个 tile。"
    "显示「定时采样」说明 X 服务器没报变化，静止画面仍会照常读屏。"
)
CAPTURE_PATH_HINT_DXGI = (
    "整帧拷贝 {full} 次；上一帧比较了 {scan}/{total} 个 tile。"
    "DXGI 给出变化的矩形，其余 tile 不再比较；只有指针移动的帧不拷贝。"
)
CAPTURE_PATH_SPREAD = (
    "最近一次变化由 {rects} 个矩形组成、并集覆盖 {area} 像素，"
    "读取只能覆盖它们的并集。"
)
ENCODE_P95_LABEL = "编码耗时 P95"
SEND_LATENCY_LABEL = "送出延迟 P95"
SEND_LATENCY_HINT = "从采集完成到画面被送出宿主所耗时间的 P95，含编码与排队。"
KEYFRAMES_LABEL = "关键帧"
KEYFRAMES_HINT = (
    "自启动累计送出 {frames} 帧画面，其中 {keyframes} 帧为关键帧；"
    "首帧、编码器重建或观看端请求都会触发关键帧。"
)
GRAB_P95_LABEL = "抓屏耗时 P95"
GRAB_HINT = (
    "窗口内抓屏 {value} 次，最慢 {max} ms；另有 {skipped} 个采样因服务器"
    "没报变化被直接跳过。没有变化、没有发布帧的采样也算抓屏。"
)
BACKEND_LABEL = "采集后端"
CAPTURE_BACKEND_HINT_PREFIX = "采集后端："
CAPTURE_STOPPED_SUFFIX = " (未运行)"
INPUT_BACKEND_LABEL = "输入后端"
INPUT_UNAVAILABLE_SUFFIX = " (不可用)"
QUEUE_LABEL = "队列深度"
MEMORY_LABEL = "宿主内存"
MEMORY_HINT_PREFIX = "启动以来峰值："
UPTIME_LABEL = "运行时长"
# The header chip's two words, matching `stats.live` / `stats.idle` in zh-CN.json.
LIVE_STATE_LABELS = {"live": "采集中", "idle": "空闲"}
NO_INPUT_TEXT = "暂无输入"
NO_VIEWER_TEXT = "暂无客户端上报"
NO_SESSIONS_TEXT = "当前没有连接。"
# The unpainted-frames reading and its hover text, matching `stats.ackBacklog`
# and `stats.ackBacklogHint` in zh-CN.json.
ACK_BACKLOG_TEXT = "未涂帧 {inflight}/{window}"
ACK_BACKLOG_HINT = (
    "观看端每涂完一帧会确认一次；当前有 {inflight} 张画面已送出但尚未确认涂完，"
    "宿主允许的未涂窗口为 {window} 张。未涂数达到窗口时宿主会暂缓送出下一帧。"
)
# The acknowledgement cadence reading and its hover text, matching
# `stats.ackCadence` / `stats.ackCadenceHint` in zh-CN.json and
# `kViewerAckStaleMs` on the host.
ACK_CADENCE_TEXT = "确认间隔 {interval} · 上次确认 {age} 前"
ACK_CADENCE_HINT = (
    "观看端每涂完一帧确认一次：近几次确认的平均间隔为 {interval}，最近一次在 "
    "{age} 前。宿主据此把允许的未涂窗口定为 {window} 张（间隔 ≥ 800 ms 收窄到 "
    "1 张，≥ 400 ms 收窄到 2 张，否则 3 张）；超过 3 s 未有新确认时不再据此"
    "暂缓发送。"
)
ACK_STALE_MS = 3000


def format_span_ms(ms: int) -> str:
    """Mirror of `inputAgo` in frontend/src/lib/host-stream.ts."""
    if ms < 0:
        return "0 ms"
    if ms < 1000:
        return f"{int(ms + 0.5)} ms"
    if ms < 60000:
        return f"{ms / 1000:.1f} s"
    return f"{int(ms / 60000 + 0.5)} min"

# The zh-CN hover strings the card prints for a carrier that is not QUIC,
# keyed by the reason code `/api/stats` reports. The probe reloads the page
# with lang=zh-CN, so a missing reason in the title means the fallback
# explanation never reached the UI.
CARRIER_REASONS = {
    "peer-not-quic": "宿主在服务 QUIC，但对端从别的协议接入",
    "quic-unavailable": "本机没有可用的 QUIC 监听",
    "relay-fallback": "中继阶梯选中了非 QUIC 端点",
    "carrier-closed": "传输在会话开始前就已关闭",
}

KICK_JS = r"""(() => {
  const row = document.querySelector('[data-session-id="%s"]');
  if (!row) return 'no-row';
  const button = row.querySelector('[data-kick]');
  if (!button) return 'no-button';
  if (button.disabled) return 'disabled';
  button.click();
  return 'clicked';
})()"""


def session_rows(raw) -> list[dict]:
    """Normalize the rows read from the page; malformed entries are skipped."""
    def names(value) -> list[str] | None:
        if value is None:
            return None
        return [name for name in str(value).split(",") if name]

    def pair(value) -> tuple[int, int] | None:
        if value in (None, ""):
            return None
        parts = str(value).split(",")
        if len(parts) != 2:
            raise ValueError(f"not a count/byte pair: {value!r}")
        return int(parts[0]), int(parts[1])

    def triple(value) -> tuple[int, int, int] | None:
        if value in (None, ""):
            return None
        parts = str(value).split(",")
        if len(parts) != 3:
            raise ValueError(f"not a drops/backlog/control triple: {value!r}")
        return int(parts[0]), int(parts[1]), int(parts[2])

    def rung(value) -> tuple[str, float | None] | None:
        if value in (None, ""):
            return None
        parts = str(value).split(",")
        if len(parts) != 2 or not parts[0]:
            raise ValueError(f"not a codec/rate pair: {value!r}")
        return parts[0], (float(parts[1]) if parts[1] != "" else None)

    rows: list[dict] = []
    for item in raw or []:
        try:
            kick_id = item.get("kickId")
            rows.append(
                {
                    "id": int(item.get("id")),
                    "text": str(item.get("text") or ""),
                    "kick_label": item.get("kickLabel"),
                    "kick_id": int(kick_id) if kick_id not in (None, "") else None,
                    "carrier": (
                        str(item["carrier"]).strip()
                        if item.get("carrier") not in (None, "")
                        else None
                    ),
                    "carrier_kind": item.get("carrierKind"),
                    "carrier_title": str(item.get("carrierTitle") or ""),
                    "channels": names(item.get("channels")),
                    "channels_text": str(item.get("channelsText") or ""),
                    "refused": names(item.get("refused")) or [],
                    "refused_text": str(item.get("refusedText") or ""),
                    "refused_title": str(item.get("refusedTitle") or ""),
                    "video": pair(item.get("video")),
                    "video_text": str(item.get("videoText") or ""),
                    "audio": pair(item.get("audio")),
                    "audio_text": str(item.get("audioText") or ""),
                    "rtt": (
                        int(item["rtt"])
                        if item.get("rtt") not in (None, "")
                        else None
                    ),
                    "rtt_text": str(item.get("rttText") or ""),
                    "no_viewer": bool(item.get("noViewer")),
                    "no_viewer_text": str(item.get("noViewerText") or ""),
                    "viewer_dropped": (
                        int(item["viewerDropped"])
                        if item.get("viewerDropped") not in (None, "")
                        else None
                    ),
                    "viewer_dropped_text": str(
                        item.get("viewerDroppedText") or ""
                    ),
                    "rx": (
                        int(item["rx"])
                        if item.get("rx") not in (None, "")
                        else None
                    ),
                    "rx_text": str(item.get("rxText") or ""),
                    "first_frame": (
                        int(item["firstFrame"])
                        if item.get("firstFrame") not in (None, "")
                        else None
                    ),
                    "first_frame_text": str(item.get("firstFrameText") or ""),
                    "input": (
                        int(item["input"])
                        if item.get("input") not in (None, "")
                        else None
                    ),
                    "input_text": str(item.get("inputText") or ""),
                    "no_input": bool(item.get("noInput")),
                    "no_input_text": str(item.get("noInputText") or ""),
                    "pressure": triple(item.get("pressure")),
                    "pressure_text": str(item.get("pressureText") or ""),
                    "pressure_note": (
                        str(item["pressureNote"])
                        if item.get("pressureNote") not in (None, "")
                        else None
                    ),
                    "pressure_note_text": str(item.get("pressureNoteText") or ""),
                    "drop_trend": (
                        str(item["dropTrend"])
                        if item.get("dropTrend") not in (None, "")
                        else None
                    ),
                    "drop_trend_text": str(item.get("dropTrendText") or ""),
                    "stale": bool(item.get("stale")),
                    "stale_text": str(item.get("staleText") or ""),
                    "ack": (
                        str(item["ack"])
                        if item.get("ack") not in (None, "")
                        else None
                    ),
                    "ack_text": str(item.get("ackText") or ""),
                    "ack_title": str(item.get("ackTitle") or ""),
                    "ack_held": (
                        str(item["ackHeld"])
                        if item.get("ackHeld") not in (None, "")
                        else None
                    ),
                    "cadence": (
                        str(item["cadence"])
                        if item.get("cadence") not in (None, "")
                        else None
                    ),
                    "cadence_text": str(item.get("cadenceText") or ""),
                    "cadence_title": str(item.get("cadenceTitle") or ""),
                    "cadence_lapsed": (
                        str(item["cadenceLapsed"])
                        if item.get("cadenceLapsed") not in (None, "")
                        else None
                    ),
                    "stream": rung(item.get("stream")),
                    "stream_text": str(item.get("streamText") or ""),
                }
            )
        except (TypeError, ValueError):
            continue
    return rows


def channel_problem(row: dict, session: dict) -> str | None:
    """Why the row's channel list disagrees with `/api/stats`, or None."""
    channels = session.get("channels") or {}
    granted = [name for name in CHANNEL_ORDER if channels.get(name)]
    if row.get("channels") is None:
        return "row shows no channel list"
    if row["channels"] != granted:
        return (
            f"row channels {row['channels']!r} do not match /api/stats "
            f"{granted!r}"
        )
    want_text = (
        " · ".join(CHANNEL_LABELS[name] for name in granted)
        if granted
        else "未协商通道"
    )
    if row.get("channels_text") != want_text:
        return (
            f"row channel text {row.get('channels_text')!r} is not "
            f"{want_text!r}"
        )
    refused = [str(name) for name in (session.get("channels_refused") or [])]
    if row.get("refused") != refused:
        return (
            f"row refused channels {row.get('refused')!r} do not match "
            f"/api/stats {refused!r}"
        )
    if refused:
        want_refused = "未授予：" + " · ".join(
            CHANNEL_LABELS.get(name, name) for name in refused
        )
        if row.get("refused_text") != want_refused:
            return (
                f"row refused text {row.get('refused_text')!r} is not "
                f"{want_refused!r}"
            )
        if CHANNELS_REFUSED_HINT not in row.get("refused_title", ""):
            return (
                "row refused channels hover text does not explain the host "
                f"gate (title {row.get('refused_title')!r})"
            )
    elif row.get("refused_text"):
        return (
            f"row prints refused text {row.get('refused_text')!r} but "
            "/api/stats reports none"
        )
    return None


def carrier_problem(row: dict, transport: dict | None) -> str | None:
    """Why the row's carrier badge disagrees with `/api/stats`, or None."""
    label = str((transport or {}).get("label") or "").strip()
    if not label:
        # An older core that does not report the carrier shows no badge.
        if row["carrier"] is None:
            return None
        return (
            f"row shows carrier {row['carrier']!r} but /api/stats reports none"
        )
    if row["carrier"] != label:
        return (
            f"row carrier {row['carrier']!r} does not match the host's "
            f"label {label!r}"
        )
    quic = (transport or {}).get("carrier") == "quic"
    want_kind = "quic" if quic else "fallback"
    if row["carrier_kind"] != want_kind:
        return (
            f"row carrier {label!r} is marked {row['carrier_kind']!r} "
            f"instead of {want_kind!r}"
        )
    title = row["carrier_title"]
    if label not in title:
        return (
            f"row carrier {label!r} hover text does not name it "
            f"(title {title!r})"
        )
    if not quic:
        reason = str((transport or {}).get("reason") or "").strip()
        expected = CARRIER_REASONS.get(reason, reason)
        if expected and expected not in title:
            return (
                f"row carrier {label!r} hover text does not give the fallback "
                f"reason {expected!r} (title {title!r})"
            )
    return None


def traffic_size(size: int) -> str:
    """Mirror of `trafficSize` in frontend/src/lib/host-stream.ts."""
    if size <= 0:
        return "—"
    if size >= 1024 * 1024:
        mib = size / (1024 * 1024)
        return f"{mib / 1024:.1f} GiB" if mib >= 1024 else f"{mib:.0f} MiB"
    if size >= 1024:
        return f"{math.floor(size / 1024 + 0.5)} KiB"
    return f"{size} B"


def format_kbps(kbps: float) -> str:
    """Mirror of `formatKbps` in frontend/src/lib/host-stream.ts."""
    if not math.isfinite(kbps) or kbps <= 0:
        return "—"
    if kbps >= 1000:
        return f"{kbps / 1000:.1f} Mbps"
    return f"{math.floor(kbps + 0.5)} kbps"


def media_problem(row: dict, session: dict) -> str | None:
    """Why the row's per-channel traffic disagrees with `/api/stats`, or None."""
    channels = session.get("channels") or {}
    frames = int(session.get("stream_frames") or 0)
    if channels.get("video") and frames > 0:
        want = (frames, int(session.get("stream_bytes") or 0))
        if row.get("video") != want:
            return (
                f"row video traffic {row.get('video')!r} does not match "
                f"/api/stats {want!r}"
            )
        want_text = f"视频流 {want[0]} 帧 · {traffic_size(want[1])}"
        if row.get("video_text") != want_text:
            return (
                f"row video text {row.get('video_text')!r} is not {want_text!r}"
            )
    elif row.get("video") is not None:
        return (
            f"row counts video {row['video']!r} but the session carries no "
            "reported video traffic"
        )
    if channels.get("audio"):
        want = (
            int(session.get("audio_packets") or 0),
            int(session.get("audio_bytes") or 0),
        )
        if row.get("audio") != want:
            return (
                f"row audio traffic {row.get('audio')!r} does not match "
                f"/api/stats {want!r}"
            )
        want_text = f"音频 {want[0]} 包 · {traffic_size(want[1])}"
        kbps = session.get("audio_kbps")
        if kbps is not None:
            want_text += (
                " · 当前静音" if int(kbps) == 0
                else f" · {format_kbps(float(kbps))}"
            )
        if row.get("audio_text") != want_text:
            return (
                f"row audio text {row.get('audio_text')!r} is not {want_text!r}"
            )
    elif row.get("audio") is not None:
        return (
            f"row counts audio {row['audio']!r} but the session carries no "
            "audio channel"
        )
    return None


def video_message_problem(row: dict, session: dict) -> str | None:
    """Live check for a growing counter: the row's snapshot may lag behind
    `/api/stats` (the card polls every 2 s), so the numbers only have to be a
    real earlier reading and the text has to match the numbers it shows."""
    traffic = row.get("video")
    if traffic is None:
        return "row shows no video traffic"
    frames, size = traffic
    if frames <= 0 or size <= 0:
        return f"row video traffic {traffic!r} is empty"
    want_text = f"视频流 {frames} 帧 · {traffic_size(size)}"
    if row.get("video_text") != want_text:
        return f"row video text {row.get('video_text')!r} is not {want_text!r}"
    host = (
        int(session.get("stream_frames") or 0),
        int(session.get("stream_bytes") or 0),
    )
    if frames > host[0] or size > host[1]:
        return f"row video traffic {traffic!r} is ahead of /api/stats {host!r}"
    return None


def live_media_problem(row: dict, session: dict) -> str | None:
    """The live row's media lines: video counts a real (possibly earlier)
    reading, audio is absent because this viewer never asked for it."""
    problem = video_message_problem(row, session)
    if problem is not None:
        return problem
    if row.get("audio") is not None:
        return (
            f"row prints audio traffic {row['audio']!r} on a session that "
            "carries no audio channel"
        )
    return None


# The codec names the stats card prints for the host's `stream_codec` bytes,
# matching `streamCodecLabel` in frontend/src/lib/host-stream.ts.
STREAM_CODEC_LABELS = {
    "h264": "H.264",
    "vp8": "VP8",
    "vp9": "VP9",
    "av1": "AV1",
}


def stream_label(codec) -> str:
    """Mirror of `streamCodecLabel` in the frontend's host-stream helpers."""
    return STREAM_CODEC_LABELS.get(str(codec or "").strip().lower(), "")


def stream_summary(codec, kbps) -> str:
    """Mirror of `streamSummary`: codec, and its rate once a window closed."""
    label = stream_label(codec)
    if not label:
        return ""
    if kbps is None or not math.isfinite(float(kbps)) or float(kbps) <= 0:
        return label
    return f"{label} · {format_kbps(float(kbps))}"


def stream_problem(row: dict, session: dict) -> str | None:
    """Why the row's stream rung disagrees with `/api/stats`, or None.

    The row names the codec the host is encoding for this viewer and, once a
    rate window has closed, the bits per second it receives now, in the same
    words the full stats card uses. A session on tiles (or a core that reports
    no codec) hides the item instead of printing a placeholder."""
    codec = session.get("stream_codec")
    kbps = session.get("stream_kbps")
    expected = stream_summary(codec, kbps)
    value = row.get("stream")
    if not expected:
        if value is not None:
            return (
                f"row prints stream {row.get('stream_text')!r} although "
                f"/api/stats reports codec {codec!r}"
            )
        return None
    if value is None:
        return (
            f"row shows no stream rung although /api/stats reports {expected!r}"
        )
    shown_label, shown_kbps = value
    if shown_label != stream_label(codec):
        return (
            f"row stream codec {shown_label!r} disagrees with /api/stats "
            f"codec {codec!r}"
        )
    if kbps is not None and shown_kbps != float(kbps):
        return (
            f"row stream rate {shown_kbps!r} disagrees with /api/stats "
            f"stream_kbps {kbps}"
        )
    text = row.get("stream_text") or ""
    if text != expected:
        return f"row stream text {text!r} is not {expected!r}"
    return None


def live_stream_problem(row: dict, session: dict) -> str | None:
    """Why the live page's stream rung cannot be trusted against `/api/stats`.

    The codec the host encodes for a viewer is stable, so it must match
    exactly. The rate comes from the host's last closed window while the card
    polls every two seconds, so a page reading may be an earlier window and is
    not compared by equality; it has to be present once the host reports one
    and the text has to match the number the row itself carries."""
    codec = session.get("stream_codec")
    label = stream_label(codec)
    value = row.get("stream")
    if not label:
        if value is not None:
            return (
                f"row prints stream {row.get('stream_text')!r} although "
                f"/api/stats reports codec {codec!r}"
            )
        return None
    if value is None:
        return (
            f"row shows no stream rung although /api/stats reports codec "
            f"{codec!r}"
        )
    shown_label, shown_kbps = value
    if shown_label != label:
        return (
            f"row stream codec {shown_label!r} disagrees with /api/stats "
            f"codec {codec!r}"
        )
    host_kbps = session.get("stream_kbps")
    if shown_kbps is None or shown_kbps <= 0:
        if host_kbps is not None and float(host_kbps) > 0:
            return (
                "row shows no stream rate although /api/stats reports "
                f"stream_kbps {host_kbps}"
            )
        expected = label
    else:
        expected = f"{label} · {format_kbps(shown_kbps)}"
    text = row.get("stream_text") or ""
    if text != expected:
        return f"row stream text {text!r} is not {expected!r}"
    return None


def parse_input_ago(text: str) -> int | None:
    """Mirror of `inputAgo` in frontend/src/lib/host-stream.ts."""
    value = text.strip()
    match = re.fullmatch(r"(\d+) ms", value)
    if match:
        return int(match.group(1))
    match = re.fullmatch(r"(\d+\.\d) s", value)
    if match:
        return int(round(float(match.group(1)) * 1000))
    match = re.fullmatch(r"(\d+) min", value)
    if match:
        return int(match.group(1)) * 60000
    return None


def frame_age_problem(metrics: dict, pipeline: dict) -> str | None:
    """Why the card's last-frame row disagrees with `/api/stats`, or None.

    The row appears when the host reports `since_frame_ms`; a core that omits
    it (or has not produced a frame) hides the row instead of printing a dash.
    The age grows on a still desktop, so a reading may lag the host's clock by
    one two-second poll; anything further is a disagreement. The hover text
    must name the read age and the skipped slots, since that pair is what
    separates a still desktop from a stopped capture loop.
    """
    since = pipeline.get("since_frame_ms")
    row = metrics.get(FRAME_AGE_LABEL)
    if since is None:
        if row is not None:
            return (
                f"page shows frame age {row.get('value')!r} on a core that "
                "does not report since_frame_ms"
            )
        return None
    if row is None:
        return (
            "page shows no frame age although /api/stats reports "
            f"since_frame_ms {since}"
        )
    shown = parse_input_ago(str(row.get("value") or ""))
    if shown is None:
        return f"frame age {row.get('value')!r} is not an inputAgo duration"
    if abs(shown - int(since)) > FRAME_AGE_WINDOW_MS:
        return (
            f"frame age {shown} ms disagrees with /api/stats "
            f"since_frame_ms {since}"
        )
    title = str(row.get("title") or "")
    if "最近一次读屏在" not in title or "个采样" not in title:
        return (
            f"frame age hover text {title!r} does not explain the read age "
            "and skipped slots"
        )
    return None


def liveness_problem(metrics: dict, pipeline: dict) -> str | None:
    """Why the card's capture-state row disagrees with `/api/stats`, or None.

    The host already turns the two ages into one of five words; the card must
    print that word (not apply its own thresholds) and carry the shared hint.
    A core that omits `state` hides the row.
    """
    state = pipeline.get("state")
    row = metrics.get(LIVENESS_LABEL)
    if not state:
        if row is not None:
            return (
                f"page shows capture state {row.get('value')!r} on a core "
                "that does not report it"
            )
        return None
    want = LIVENESS_LABELS.get(str(state))
    if want is None:
        return f"/api/stats reports an unknown capture state {state!r}"
    if row is None:
        return (
            f"page shows no capture state although /api/stats reports "
            f"{state!r}"
        )
    if row.get("value") != want:
        return (
            f"capture state {row.get('value')!r} is not {want!r} "
            f"(state {state!r})"
        )
    if row.get("title") != LIVENESS_HINT:
        return (
            f"capture state hover text {row.get('title')!r} is not the "
            "shared liveness hint"
        )
    return None


def live_state_problem(view: dict, pipeline: dict) -> str | None:
    """Why the card header's live/idle chip disagrees with `/api/stats`, or None.

    The full card pairs the host's `pipeline.measured` flag with two words:
    `采集中` once a capture window was measured, `空闲` before that. The
    summary card's header must carry the same chip and the same word for the
    same flag, and must not print either word before a reading landed.
    """
    measured = bool(pipeline.get("measured"))
    want_state = "live" if measured else "idle"
    want_text = LIVE_STATE_LABELS[want_state]
    if not view.get("present"):
        return (
            "card header shows no live-state chip although /api/stats "
            f"reports measured={measured}"
        )
    state = str(view.get("state") or "")
    if state != want_state:
        return (
            f"live-state chip reports {state!r} although /api/stats "
            f"reports measured={measured}"
        )
    text = str(view.get("text") or "")
    if text != want_text:
        return (
            f"live-state chip text {text!r} is not {want_text!r} "
            f"(measured={measured})"
        )
    return None


def audio_format(sample_rate: int, channels: int) -> str:
    """Mirror of `audioFormatText` in frontend/src/lib/audio-stats.ts."""
    rate = (
        f"{math.floor(sample_rate / 1000 + 0.5)} kHz"
        if sample_rate >= 1000
        else f"{sample_rate} Hz"
    )
    layout = (
        AUDIO_MONO if channels == 1
        else AUDIO_STEREO if channels == 2
        else f"{channels} ch"
    )
    return f"{rate} · {layout}"


def audio_problem(metrics: dict, audio: dict | None) -> str | None:
    """Why the card's loopback audio rows disagree with `/api/stats`, or None.

    An available hub names the format viewers receive, how many are listening
    and the current bitrate, plus the quality profile when the core reports
    one; an unavailable hub says so and carries the host's own reason on
    hover, and hides the bitrate and quality rows rather than printing zeros.
    A core without the block hides all three rows.
    """
    row = metrics.get(AUDIO_LABEL)
    bitrate = metrics.get(AUDIO_BITRATE_LABEL)
    quality = metrics.get(AUDIO_QUALITY_LABEL)
    if not audio:
        if row is not None or bitrate is not None or quality is not None:
            return (
                "page shows loopback audio rows on a core that reports no "
                "audio block"
            )
        return None
    if audio.get("available") is True:
        if row is None:
            return (
                "page shows no audio row although the host reports loopback "
                "audio available"
            )
        want = (
            f"{audio_format(int(audio.get('sample_rate') or 0), int(audio.get('channels') or 0))}"
            f" · {int(audio.get('listeners') or 0)}{AUDIO_LISTENERS_SUFFIX}"
        )
        if row.get("value") != want:
            return f"audio row {row.get('value')!r} is not {want!r}"
        backend = str(audio.get("backend") or "").strip()
        want_title = f"{AUDIO_BACKEND_PREFIX}{backend}" if backend else want
        if row.get("title") != want_title:
            return (
                f"audio row hover text {row.get('title')!r} is not "
                f"{want_title!r}"
            )
        if bitrate is None:
            return (
                "page shows no audio bitrate row although the host reports "
                "loopback audio available"
            )
        want_rate = format_kbps(float(audio.get("kbps") or 0))
        if bitrate.get("value") != want_rate:
            return (
                f"audio bitrate {bitrate.get('value')!r} is not {want_rate!r}"
            )
        want_quality = AUDIO_QUALITY_LABELS.get(str(audio.get("quality")))
        if want_quality is None:
            if quality is not None:
                return (
                    f"page shows audio quality {quality.get('value')!r} on a "
                    "core that reports no known profile"
                )
        elif quality is None:
            return (
                "page shows no audio quality row although /api/stats reports "
                f"{audio.get('quality')!r}"
            )
        elif quality.get("value") != want_quality:
            return (
                f"audio quality {quality.get('value')!r} is not "
                f"{want_quality!r}"
            )
        return None
    if row is None:
        return (
            "page shows no audio row although the host reports loopback "
            "audio unavailable"
        )
    if row.get("value") != AUDIO_OFF:
        return f"audio row {row.get('value')!r} is not {AUDIO_OFF!r}"
    note = str(audio.get("note") or "").strip()
    want_title = note or AUDIO_OFF
    if row.get("title") != want_title:
        return (
            f"audio row hover text {row.get('title')!r} is not {want_title!r}"
        )
    if bitrate is not None or quality is not None:
        return (
            "page prints audio bitrate/quality rows while the host reports "
            "loopback audio unavailable"
        )
    return None


def p95_ms(us) -> str:
    """Mirror of the summary card's `${(us / 1000).toFixed(1)} ms`."""
    return f"{float(us or 0) / 1000:.1f} ms"


def capture_path_problem(metrics: dict, capture: dict | None) -> str | None:
    """Why the card's capture-path row disagrees with `/api/stats`, or None.

    The row appears only when the host reports how it notices change (xcb
    damage watch, timer polling or DXGI rectangles); a synthetic source or an
    older core reports none and must hide the row. The hover text names the
    read counts and, for several X11 rectangles, their union.
    """
    row = metrics.get(CAPTURE_PATH_LABEL)
    data = capture or {}
    damage = str(data.get("damage") or "").strip()
    want = CAPTURE_PATH_VALUES.get(damage)
    if want is None:
        if row is not None:
            return (
                f"page shows capture path {row.get('value')!r} on a core that "
                f"reports damage {damage!r}"
            )
        return None
    if row is None:
        return (
            f"page shows no capture path row although /api/stats reports "
            f"damage {damage!r}"
        )
    if row.get("value") != want:
        return (
            f"capture path {row.get('value')!r} is not {want!r} "
            f"(damage {damage!r})"
        )
    if damage == "dxgi":
        want_title = CAPTURE_PATH_HINT_DXGI.format(
            full=int(data.get("full_grabs") or 0),
            scan=int(data.get("tile_scan") or 0),
            total=int(data.get("tile_total") or 0),
        )
    else:
        want_title = CAPTURE_PATH_HINT.format(
            full=int(data.get("full_grabs") or 0),
            rect=int(data.get("rect_grabs") or 0),
            scan=int(data.get("tile_scan") or 0),
            total=int(data.get("tile_total") or 0),
        )
        rects = int(data.get("damage_rects") or 0)
        if rects > 1:
            want_title += CAPTURE_PATH_SPREAD.format(
                rects=rects, area=int(data.get("damage_area") or 0)
            )
    if row.get("title") != want_title:
        return (
            f"capture path hover text {row.get('title')!r} is not "
            f"{want_title!r}"
        )
    return None


def encode_p95_problem(
    metrics: dict, pipeline: dict, seen: list[str] | None = None
) -> str | None:
    """Why the card's encode-P95 row disagrees with `/api/stats`, or None.

    The page polls every two seconds while the host closes a stats window each
    second, so a reading may lag the current API value; `seen` collects the
    formats the host reported during the wait and accepts a matching older
    reading. Before the first measured window the row must stay hidden.
    """
    row = metrics.get(ENCODE_P95_LABEL)
    if not pipeline.get("measured"):
        if row is not None:
            return (
                f"page shows encode P95 {row.get('value')!r} before the host "
                "measured a window"
            )
        return None
    if row is None:
        return (
            "page shows no encode P95 row although /api/stats reports a "
            f"measured window ({p95_ms(pipeline.get('encode_p95_us'))})"
        )
    got = str(row.get("value") or "")
    if not re.fullmatch(r"\d+\.\d ms", got):
        return f"encode P95 {got!r} is not a millisecond reading"
    want = p95_ms(pipeline.get("encode_p95_us"))
    if got != want and (seen is None or got not in seen):
        return (
            f"encode P95 {got!r} disagrees with /api/stats {want!r}"
        )
    return None


def send_latency_problem(
    metrics: dict, pipeline: dict, seen: list[str] | None = None
) -> str | None:
    """Why the card's send-latency row disagrees with `/api/stats`, or None.

    `age_p95_us` is the window's 95th percentile from capture complete to the
    frame leaving the host. The row only exists when the window is measured
    and actually sent a frame (age > 0); a host that sent nothing must hide
    it instead of printing 0.0 ms. The hover text explains what the number
    covers, so it is compared to the same sentence the summary card carries.
    """
    row = metrics.get(SEND_LATENCY_LABEL)
    age_us = int(pipeline.get("age_p95_us") or 0)
    if not pipeline.get("measured") or age_us <= 0:
        if row is not None:
            return (
                f"page shows send latency {row.get('value')!r} on a host "
                f"with age_p95_us={age_us} "
                f"measured={bool(pipeline.get('measured'))}"
            )
        return None
    if row is None:
        return (
            "page shows no send latency row although /api/stats reports "
            f"age_p95_us={age_us}"
        )
    got = str(row.get("value") or "")
    if not re.fullmatch(r"\d+\.\d ms", got):
        return f"send latency {got!r} is not a millisecond reading"
    want = p95_ms(age_us)
    if got != want and (seen is None or got not in seen):
        return f"send latency {got!r} disagrees with /api/stats {want!r}"
    if str(row.get("title") or "") != SEND_LATENCY_HINT:
        return (
            f"send latency hover text {row.get('title')!r} is not "
            f"{SEND_LATENCY_HINT!r}"
        )
    return None


def keyframes_problem(
    metrics: dict,
    capture: dict | None,
    seen: list[str] | None = None,
    seen_titles: list[str] | None = None,
) -> str | None:
    """Why the card's keyframes row disagrees with `/api/stats`, or None.

    The row prints the host's lifetime pair as `keyframes/frames`. A core that
    does not report the counters, or a host that published no frame yet, must
    hide the row instead of printing 0/0. The hover text repeats both numbers,
    so it is accepted from an earlier poll the same way the value is.
    """
    data = capture or {}
    row = metrics.get(KEYFRAMES_LABEL)
    frames = int(data.get("frames") or 0)
    raw_keyframes = data.get("keyframes")
    if frames <= 0 or raw_keyframes is None:
        if row is not None:
            return (
                f"page shows keyframes {row.get('value')!r} on a host with "
                f"frames={frames} keyframes={raw_keyframes!r}"
            )
        return None
    if row is None:
        return (
            "page shows no keyframes row although /api/stats reports "
            f"{raw_keyframes}/{frames}"
        )
    got = str(row.get("value") or "").strip()
    if not re.fullmatch(r"\d+/\d+", got):
        return f"keyframes {got!r} is not a keyframes/frames pair"
    keyframes = int(raw_keyframes)
    want = f"{keyframes}/{frames}"
    if got != want and (seen is None or got not in seen):
        return f"keyframes {got!r} disagrees with /api/stats {want!r}"
    want_title = KEYFRAMES_HINT.format(frames=frames, keyframes=keyframes)
    title = str(row.get("title") or "")
    if title != want_title and (seen_titles is None or title not in seen_titles):
        return f"keyframes hover text {title!r} is not {want_title!r}"
    return None


def grab_p95_problem(
    metrics: dict,
    pipeline: dict,
    seen: list[str] | None = None,
    seen_titles: list[str] | None = None,
) -> str | None:
    """Why the card's grab-P95 row disagrees with `/api/stats`, or None.

    The row only exists when the host timed at least one screen read in the
    window; a synthetic or non-reading source leaves `grabs` at zero and must
    hide the row instead of printing 0.0 ms. The hover text repeats the read
    count, slowest read and skipped slots from the same reading as the value.
    """
    row = metrics.get(GRAB_P95_LABEL)
    grabs = int(pipeline.get("grabs") or 0)
    if not pipeline.get("measured") or grabs <= 0:
        if row is not None:
            return (
                f"page shows grab P95 {row.get('value')!r} on a host with "
                f"grabs={grabs} measured={bool(pipeline.get('measured'))}"
            )
        return None
    if row is None:
        return (
            f"page shows no grab P95 row although /api/stats reports {grabs} "
            "screen reads"
        )
    got = str(row.get("value") or "")
    if not re.fullmatch(r"\d+\.\d ms", got):
        return f"grab P95 {got!r} is not a millisecond reading"
    want = p95_ms(pipeline.get("grab_p95_us"))
    if got != want and (seen is None or got not in seen):
        return f"grab P95 {got!r} disagrees with /api/stats {want!r}"
    want_title = GRAB_HINT.format(
        value=grabs,
        max=f"{float(pipeline.get('grab_max_us') or 0) / 1000:.1f}",
        skipped=int(pipeline.get("grab_skips") or 0),
    )
    title = str(row.get("title") or "")
    if title != want_title and (seen_titles is None or title not in seen_titles):
        return (
            f"grab P95 hover text {title!r} is not {want_title!r}"
        )
    return None


def queue_problem(
    metrics: dict, pipeline: dict, seen: list[str] | None = None
) -> str | None:
    """Why the card's queue-depth row disagrees with `/api/stats`, or None.

    The row appears when the host reports `queue_depth`; a core that omits it
    hides the row instead of printing a placeholder. The host resets the
    counter every stats window while the page polls every two seconds, so a
    reading from an earlier window is accepted when `seen` holds it.
    """
    row = metrics.get(QUEUE_LABEL)
    depth = pipeline.get("queue_depth")
    if depth is None:
        if row is not None:
            return (
                f"page shows queue depth {row.get('value')!r} on a core that "
                "does not report queue_depth"
            )
        return None
    if row is None:
        return (
            "page shows no queue depth although /api/stats reports "
            f"queue_depth {depth}"
        )
    got = str(row.get("value") or "").strip()
    if not re.fullmatch(r"\d+", got):
        return f"queue depth {got!r} is not a whole number"
    if int(got) != int(depth) and (seen is None or got not in seen):
        return f"queue depth {got!r} disagrees with /api/stats {depth}"
    return None


def capture_backend_problem(metrics: dict, capture: dict | None) -> str | None:
    """Why the card's capture backend row disagrees with `/api/stats`, or None.

    The value is the backend name, marked ` (未运行)` when
    `/api/stats.capture.running` is false; an older core that omits `running`
    must not look stopped. The hover text repeats the home screen chip's
    explanation: the backend name on a real grabber, or the host's own reason
    when capture fell back to synthetic frames. Without either the plain value
    is the tooltip.
    """
    row = metrics.get(BACKEND_LABEL)
    if row is None:
        return "page shows no capture backend row"
    capture = capture or {}
    backend = str(capture.get("backend") or "").strip()
    value = str(row.get("value") or "").strip()
    if backend == "":
        if value != "—":
            return (
                f"capture backend {value!r} is printed on a host that "
                "reports no backend"
            )
        return None
    want = backend
    if capture.get("running") is False:
        want = f"{backend}{CAPTURE_STOPPED_SUFFIX}"
    if value != want:
        return f"capture backend {value!r} is not {want!r}"
    available = capture.get("available")
    note = str(capture.get("note") or "").strip()
    if available is True and backend != "none":
        want_title = f"{CAPTURE_BACKEND_HINT_PREFIX}{backend}"
    elif available is not True and note != "":
        want_title = note
    else:
        want_title = want
    title = str(row.get("title") or "").strip()
    if title != want_title:
        return (
            f"capture backend hover text {title!r} is not {want_title!r}"
        )
    return None


def input_backend_problem(
    metrics: dict, input_stats: dict | None
) -> str | None:
    """Why the card's input backend row disagrees with `/api/stats`, or None.

    Same words as the full stats card: the backend name, marked ` (不可用)`
    when `/api/stats.input.available` is not true, and the host's own reason
    on hover. A core without the block (or with an empty backend) hides the
    row instead of printing a dash.
    """
    row = metrics.get(INPUT_BACKEND_LABEL)
    input_stats = input_stats or {}
    backend = str(input_stats.get("backend") or "").strip()
    if backend == "":
        if row is not None:
            return (
                f"input backend {row.get('value')!r} is printed on a host "
                "that reports no input backend"
            )
        return None
    if row is None:
        return (
            "page shows no input backend row although /api/stats reports "
            f"{backend!r}"
        )
    want = backend
    if input_stats.get("available") is not True:
        want = f"{backend}{INPUT_UNAVAILABLE_SUFFIX}"
    value = str(row.get("value") or "").strip()
    if value != want:
        return f"input backend {value!r} is not {want!r}"
    note = str(input_stats.get("note") or "").strip()
    want_title = note if note != "" else want
    title = str(row.get("title") or "").strip()
    if title != want_title:
        return f"input backend hover text {title!r} is not {want_title!r}"
    return None


def parse_memory(text: str) -> tuple[float, float] | None:
    """Mirror of `memorySize` in host-stream.ts: printed size in MiB and the
    half-width of the printed unit, so roundings compare instead of strings."""
    match = re.fullmatch(r"(\d+(?:\.\d+)?) (MiB|GiB)", text.strip())
    if not match:
        return None
    value = float(match.group(1))
    if match.group(2) == "GiB":
        return value * 1024.0, 0.051 * 1024.0
    return value, 0.51


def memory_peak_problem(metrics: dict, totals: dict | None) -> str | None:
    """Why the card's host-memory hover text disagrees with `/api/stats`, or
    None. The row always renders (a dash when the platform reports nothing),
    and the hover names the peak since start only when the host reports one;
    the page polls every two seconds, so the reading may lag the host."""
    row = metrics.get(MEMORY_LABEL)
    if row is None:
        return "page shows no host memory row"
    title = str(row.get("title") or "")
    peak = int((totals or {}).get("rss_peak_bytes") or 0)
    if peak <= 0:
        if title.startswith(MEMORY_HINT_PREFIX):
            return (
                f"memory hover text {title!r} names a peak although "
                "/api/stats reports none"
            )
        return None
    if not title.startswith(MEMORY_HINT_PREFIX):
        return f"memory hover text {title!r} does not name the peak since start"
    parsed = parse_memory(title[len(MEMORY_HINT_PREFIX):])
    if parsed is None:
        return f"memory peak {title!r} is not a memory size"
    shown, tolerance = parsed
    want = peak / (1024 * 1024)
    if shown - want > tolerance:
        return (
            f"memory peak {title!r} is ahead of /api/stats rss_peak_bytes "
            f"{peak}"
        )
    if want - shown > tolerance:
        return (
            f"memory peak {title!r} disagrees with /api/stats "
            f"rss_peak_bytes {peak}"
        )
    return None


def parse_uptime(text: str) -> tuple[float, float] | None:
    """Mirror of `uptimeSpan` in host-stream.ts: printed span in seconds and
    the widest unit it dropped, so a truncated reading compares instead of
    matching strings."""
    text = text.strip()
    match = re.fullmatch(r"(\d+)s", text)
    if match:
        return float(match.group(1)), 0.0
    match = re.fullmatch(r"(\d+)m (\d+)s", text)
    if match and int(match.group(2)) < 60:
        return float(int(match.group(1)) * 60 + int(match.group(2))), 0.0
    match = re.fullmatch(r"(\d+)h (\d+)m", text)
    if match and int(match.group(2)) < 60:
        return float(int(match.group(1)) * 3600 + int(match.group(2)) * 60), 60.0
    match = re.fullmatch(r"(\d+)d (\d+)h", text)
    if match and int(match.group(2)) < 24:
        return float(int(match.group(1)) * 86400 + int(match.group(2)) * 3600), 3600.0
    return None


def uptime_problem(metrics: dict, totals: dict | None) -> str | None:
    """Why the card's uptime row disagrees with `/api/stats`, or None.

    The value is the host's own span, formatted by the shared helper. A core
    that does not report `totals.uptime_ms` hides the row instead of printing
    a made-up start time. The page polls every two seconds, so a reading may
    lag the host; the printed span truncates to its largest two units.
    """
    row = metrics.get(UPTIME_LABEL)
    uptime_ms = (totals or {}).get("uptime_ms")
    if uptime_ms is None:
        if row is not None:
            return (
                f"page shows uptime {row.get('value')!r} on a core that "
                "does not report uptime_ms"
            )
        return None
    if row is None:
        return (
            "page shows no uptime row although /api/stats reports "
            f"uptime_ms {uptime_ms}"
        )
    value = str(row.get("value") or "").strip()
    parsed = parse_uptime(value)
    if parsed is None:
        return f"uptime {value!r} is not an uptime span"
    shown, tolerance = parsed
    want = int(uptime_ms) / 1000.0
    if shown - want > 2.0:
        return (
            f"uptime {value!r} is ahead of /api/stats uptime_ms {uptime_ms}"
        )
    if want - shown > tolerance + 3.0:
        return (
            f"uptime {value!r} disagrees with /api/stats uptime_ms {uptime_ms}"
        )
    return None


def rtt_problem(row: dict, session: dict) -> str | None:
    """Why the row's viewer round-trip line disagrees with `/api/stats`, or
    None. Before the viewer sends its first health sample the row carries the
    full card's `暂无客户端上报` placeholder; once a sample arrives that
    placeholder gives way to the reported round-trip."""
    viewer = session.get("viewer") or {}
    reported = int(viewer.get("age_ms") or 0) > 0
    rtt = row.get("rtt")
    if not reported:
        if rtt is not None:
            return (
                f"row prints RTT {rtt} ms before the viewer reported a sample"
            )
        if not row.get("no_viewer"):
            return (
                "row hides the no-viewer placeholder before the viewer "
                "reports a sample"
            )
        text = row.get("no_viewer_text") or ""
        if text != NO_VIEWER_TEXT:
            return (
                f"row no-viewer placeholder text {text!r} is not "
                f"{NO_VIEWER_TEXT!r}"
            )
        return None
    if row.get("no_viewer"):
        return "row still prints the no-viewer placeholder after the viewer reported"
    want = int(viewer.get("rtt_ms") or 0)
    if rtt is None:
        return f"row shows no RTT although the viewer reported {want} ms"
    if rtt != want:
        return (
            f"row RTT {rtt} ms disagrees with /api/stats viewer.rtt_ms {want}"
        )
    text = row.get("rtt_text") or ""
    expected = f"RTT {want} ms"
    if text != expected:
        return f"row RTT text {text!r} is not {expected!r}"
    return None


def viewer_health_problem(row: dict, session: dict) -> str | None:
    """Why the row's viewer-reported drop count or receive rate disagrees
    with `/api/stats`, or None. Both come from the same health sample the
    viewer sends each second; they stay hidden before the first sample and
    a zero value (dropped no frames / received nothing) is not printed."""
    viewer = session.get("viewer") or {}
    reported = int(viewer.get("age_ms") or 0) > 0
    dropped = int(viewer.get("dropped") or 0)
    rx = int(viewer.get("rx_rate") or 0)
    shown_dropped = row.get("viewer_dropped")
    shown_rx = row.get("rx")
    if not reported:
        if shown_dropped is not None:
            return (
                f"row prints viewer drops {shown_dropped} before the viewer "
                "reported a sample"
            )
        if shown_rx is not None:
            return (
                f"row prints viewer rx {shown_rx} before the viewer "
                "reported a sample"
            )
        return None
    if dropped > 0:
        if shown_dropped is None:
            return (
                f"row hides viewer drops although /api/stats counts "
                f"{dropped}"
            )
        if shown_dropped != dropped:
            return (
                f"row viewer drops {shown_dropped} disagrees with "
                f"/api/stats viewer.dropped {dropped}"
            )
        expected = f"查看端丢弃 {dropped} 帧"
        text = row.get("viewer_dropped_text") or ""
        if text != expected:
            return f"row viewer drops text {text!r} is not {expected!r}"
    elif shown_dropped is not None:
        return (
            f"row prints viewer drops {shown_dropped} on a viewer that "
            "dropped none"
        )
    if rx > 0:
        if shown_rx is None:
            return (
                f"row hides viewer receive rate although /api/stats "
                f"reports {rx} B/s"
            )
        if shown_rx != rx:
            return (
                f"row viewer rx {shown_rx} disagrees with /api/stats "
                f"viewer.rx_rate {rx}"
            )
        expected = f"接收 {traffic_size(rx)}/s"
        text = row.get("rx_text") or ""
        if text != expected:
            return f"row viewer rx text {text!r} is not {expected!r}"
    elif shown_rx is not None:
        return (
            f"row prints viewer rx {shown_rx} on a viewer that received "
            "nothing"
        )
    return None


def viewer_ack_problem(row: dict, session: dict) -> str | None:
    """Why the row's unpainted-frames line disagrees with `/api/stats`, or
    None. Only a viewer that acknowledges painted frames reports
    `inflight_frames`/`ack_window`; the line stays hidden for every other
    viewer, before the first acknowledgement and whenever nothing is
    unpainted. Reaching the window is marked as held."""
    viewer = session.get("viewer") or {}
    frame_ack = viewer.get("frame_ack") is True
    inflight = int(viewer.get("inflight_frames") or 0)
    window = int(viewer.get("ack_window") or 0)
    shown = row.get("ack")
    if not frame_ack or inflight <= 0 or window < 1:
        if shown is not None:
            return (
                f"row prints unpainted frames {shown!r} on a viewer with "
                f"frame_ack={frame_ack!r} inflight={inflight} window={window}"
            )
        return None
    if shown is None:
        return (
            "row hides the unpainted-frames line although /api/stats "
            f"reports {inflight}/{window}"
        )
    want = f"{inflight}/{window}"
    if shown != want:
        return (
            f"row unpainted frames {shown!r} disagrees with /api/stats "
            f"{want!r}"
        )
    want_text = ACK_BACKLOG_TEXT.format(inflight=inflight, window=window)
    text = row.get("ack_text") or ""
    if text != want_text:
        return f"row unpainted-frames text {text!r} is not {want_text!r}"
    want_title = ACK_BACKLOG_HINT.format(inflight=inflight, window=window)
    title = row.get("ack_title") or ""
    if title != want_title:
        return f"row unpainted-frames hover text {title!r} is not {want_title!r}"
    want_held = "1" if inflight >= window else "0"
    if row.get("ack_held") != want_held:
        return (
            f"row unpainted-frames held marker {row.get('ack_held')!r} is not "
            f"{want_held!r} for {inflight}/{window}"
        )
    return None


def viewer_ack_cadence_problem(row: dict, session: dict) -> str | None:
    """Why the row's acknowledgement-cadence reading disagrees with
    `/api/stats`, or None. The line appears once the host measured two
    acknowledgements (`ack_interval_ms > 0`) and reports a window; it stays
    hidden for legacy viewers, before that measurement and on cores without
    the fields. It prints the averaged interval and how fresh the newest ack
    is, and marks the reading lapsed once the ack is older than the host's
    stale window (3 s)."""
    viewer = session.get("viewer") or {}
    frame_ack = viewer.get("frame_ack") is True
    interval = int(viewer.get("ack_interval_ms") or 0)
    window = int(viewer.get("ack_window") or 0)
    age = max(0, int(viewer.get("ack_age_ms") or 0))
    shown = row.get("cadence")
    if not frame_ack or interval <= 0 or window < 1:
        if shown is not None:
            return (
                f"row prints acknowledgement cadence {shown!r} on a viewer "
                f"with frame_ack={frame_ack!r} interval={interval} "
                f"window={window}"
            )
        return None
    if shown is None:
        return (
            "row hides the acknowledgement cadence although /api/stats "
            f"reports interval {interval} ms, age {age} ms, window {window}"
        )
    want = f"{interval},{age}"
    if shown != want:
        return (
            f"row acknowledgement cadence {shown!r} disagrees with /api/stats "
            f"{want!r}"
        )
    interval_text = format_span_ms(interval)
    age_text = format_span_ms(age)
    want_text = ACK_CADENCE_TEXT.format(interval=interval_text, age=age_text)
    text = row.get("cadence_text") or ""
    if text != want_text:
        return f"row acknowledgement text {text!r} is not {want_text!r}"
    want_title = ACK_CADENCE_HINT.format(
        interval=interval_text, age=age_text, window=window
    )
    title = row.get("cadence_title") or ""
    if title != want_title:
        return f"row acknowledgement hover text {title!r} is not {want_title!r}"
    want_lapsed = "1" if age > ACK_STALE_MS else "0"
    if row.get("cadence_lapsed") != want_lapsed:
        return (
            f"row acknowledgement lapsed marker {row.get('cadence_lapsed')!r} "
            f"is not {want_lapsed!r} for age {age} ms"
        )
    return None


def first_frame_problem(row: dict, session: dict) -> str | None:
    """Why the row's first-frame line disagrees with `/api/stats`, or None.
    The line appears only after the host put the first frame on the wire for
    this viewer; before that the row must stay quiet rather than print a
    made-up 0 ms."""
    want = int(session.get("first_frame_ms") or 0)
    value = row.get("first_frame")
    if want <= 0:
        if value is not None:
            return (
                f"row prints first frame {value} ms before the host sent one"
            )
        return None
    if value is None:
        return f"row shows no first frame although /api/stats reports {want} ms"
    if value != want:
        return (
            f"row first frame {value} ms disagrees with /api/stats "
            f"first_frame_ms {want}"
        )
    text = row.get("first_frame_text") or ""
    expected = f"首帧 {want} ms"
    if text != expected:
        return f"row first frame text {text!r} is not {expected!r}"
    return None


def input_problem(row: dict, session: dict) -> str | None:
    """Why the row's input activity line disagrees with `/api/stats`, or None.
    Before this viewer sends its first input event the row carries the full
    card's `暂无输入` placeholder; once events arrive that placeholder gives
    way to the count and the age since the last one."""
    want = int(session.get("input_events") or 0)
    value = row.get("input")
    if want <= 0:
        if value is not None:
            return (
                f"row prints {value} input event(s) before the viewer sent one"
            )
        if not row.get("no_input"):
            return "row hides the no-input placeholder on a quiet session"
        text = row.get("no_input_text") or ""
        if text != NO_INPUT_TEXT:
            return (
                f"row no-input placeholder text {text!r} is not "
                f"{NO_INPUT_TEXT!r}"
            )
        return None
    if row.get("no_input"):
        return "row still prints the no-input placeholder after events arrived"
    if value is None:
        return f"row shows no input activity although /api/stats counts {want}"
    if value <= 0 or value > want:
        return (
            f"row input count {value} disagrees with /api/stats "
            f"input_events {want}"
        )
    text = row.get("input_text") or ""
    match = re.fullmatch(
        r"输入 ([0-9]+) 次 · ([0-9]+(?:\.[0-9])? (?:ms|s|min)) 前", text
    )
    if not match:
        return f"row input text {text!r} is not '输入 N 次 · <age> 前'"
    if int(match.group(1)) != value:
        return (
            f"row input text {text!r} names {match.group(1)} events, "
            f"not {value}"
        )
    return None


def pressure_problem(row: dict, session: dict) -> str | None:
    """Why the row's pressure counts disagree with `/api/stats`, or None.

    The line appears only when at least one of the three counters is non-zero:
    a viewer with nothing dropped and nothing queued must not print a row of
    zeros. When present, the counts are compared with the raw numbers the host
    reports and the text with the same words the full stats card uses."""
    want = (
        int(session.get("egress_drops") or 0),
        int(session.get("backlog_bytes") or 0),
        int(session.get("control_backlog_bytes") or 0),
    )
    value = row.get("pressure")
    if max(want) <= 0:
        if value is not None:
            return (
                f"row prints pressure {value} although /api/stats reports "
                "no drops, no video backlog and no control backlog"
            )
        return None
    if value is None:
        return (
            "row shows no pressure although /api/stats reports "
            f"drops={want[0]} backlog={want[1]} control={want[2]}"
        )
    if tuple(value) != want:
        return (
            f"row pressure {value} disagrees with /api/stats "
            f"drops={want[0]} backlog={want[1]} control={want[2]}"
        )
    queue_kib = (want[1] + 512) // 1024
    expected = (
        f"累计丢帧 {want[0]} · 画面排队 {queue_kib} KiB · 控制排队 {want[2]} B"
    )
    text = row.get("pressure_text") or ""
    if text != expected:
        return f"row pressure text {text!r} is not {expected!r}"
    return None


def live_pressure_problem(row: dict, session: dict) -> str | None:
    """Why the live page's pressure line cannot be trusted against `/api/stats`.

    The page polls every two seconds, so its instantaneous queue sizes can lag
    the host reading taken a moment later and are not compared by equality; the
    cumulative drop count is monotonic and must not run ahead of the host's.
    The line's text must still match the numbers the row itself carries."""
    want = (
        int(session.get("egress_drops") or 0),
        int(session.get("backlog_bytes") or 0),
        int(session.get("control_backlog_bytes") or 0),
    )
    value = row.get("pressure")
    if value is None:
        if max(want) <= 0:
            return None
        return (
            "row shows no pressure although /api/stats reports "
            f"drops={want[0]} backlog={want[1]} control={want[2]}"
        )
    drops, backlog, control = value
    if drops > want[0]:
        return (
            f"row drop count {drops} is ahead of /api/stats "
            f"egress_drops {want[0]}"
        )
    if drops <= 0 and backlog <= 0 and control <= 0:
        return "row prints an all-zero pressure line"
    queue_kib = (backlog + 512) // 1024
    expected = (
        f"累计丢帧 {drops} · 画面排队 {queue_kib} KiB · 控制排队 {control} B"
    )
    text = row.get("pressure_text") or ""
    if text != expected:
        return f"row pressure text {text!r} is not {expected!r}"
    return None


def pressure_note_problem(row: dict, session: dict) -> str | None:
    """Why the row's one-line pressure verdict disagrees with `/api/stats`.

    The full card ranks the three pressure numbers — lost frames outrank a
    control backlog, which outranks a video backlog — and words the winner:
    a live windowed rate (`每分钟丢 N 帧`), a lifetime drop count
    (`已丢弃 N 帧`), a full reliable-channel window (`控制通道排队 N 字节`) or a
    video backlog (`画面排队 N KiB`). A healthy session carries no verdict, so
    a note on a quiet row is refused as firmly as a missing one.
    """
    drops = int(session.get("egress_drops") or 0)
    backlog = int(session.get("backlog_bytes") or 0)
    control = int(session.get("control_backlog_bytes") or 0)
    raw_rate = session.get("drop_rate_per_min")
    rate = None
    if raw_rate is not None:
        try:
            candidate = float(raw_rate)
        except (TypeError, ValueError):
            candidate = float("nan")
        if math.isfinite(candidate):
            rate = candidate
    dropping = rate > 0 if rate is not None else drops > 0
    if dropping:
        want_level = "drops"
        if rate is not None and rate > 0:
            value = int(rate) if rate.is_integer() else rate
            want_text = PRESSURE_DROP_RATE_TEXT.format(value=value)
        else:
            want_text = PRESSURE_DROPS_TEXT.format(value=drops)
    elif control > 0:
        want_level = "control"
        want_text = PRESSURE_CONTROL_TEXT.format(value=control)
    elif backlog >= PRESSURE_BACKLOG_WARN_BYTES:
        want_level = "queue"
        want_text = PRESSURE_QUEUE_TEXT.format(value=(backlog + 512) // 1024)
    else:
        want_level = None
        want_text = None
    value = row.get("pressure_note")
    text = row.get("pressure_note_text") or ""
    if want_level is None:
        if value is not None:
            return (
                f"row prints pressure note {value!r} ({text!r}) although "
                f"/api/stats reports drops={drops} backlog={backlog} "
                f"control={control} drop_rate_per_min={raw_rate!r}"
            )
        return None
    if value is None:
        return (
            f"row shows no pressure note although /api/stats reports "
            f"drops={drops} backlog={backlog} control={control} "
            f"drop_rate_per_min={raw_rate!r}"
        )
    if value != want_level or text != want_text:
        return (
            f"row pressure note ({value!r}, {text!r}) is not "
            f"({want_level!r}, {want_text!r})"
        )
    return None


def stale_problem(row: dict, session: dict) -> str | None:
    """Why the row's stale marker disagrees with `/api/stats`, or None.

    A viewer reports health every second; once its last sample is older than
    six seconds the numbers beside it describe a viewer that stopped
    answering, so the row must say so in the same word as the full card and
    drop the marker as soon as a sample arrives again.
    """
    age = int((session.get("viewer") or {}).get("age_ms") or 0)
    want = age > STALE_AGE_MS
    shown = bool(row.get("stale"))
    if want and not shown:
        return (
            f"row does not mark the viewer stale although /api/stats viewer "
            f"age_ms is {age}"
        )
    if not want and shown:
        return (
            f"row marks the viewer stale although /api/stats viewer age_ms "
            f"is {age}"
        )
    if shown and row.get("stale_text") != STALE_TEXT:
        return f"row stale text {row.get('stale_text')!r} is not {STALE_TEXT!r}"
    return None


def drop_trend_problem(row: dict, session: dict) -> str | None:
    """Why the row's drop-rate line disagrees with `/api/stats`, or None.

    The line only exists once the lifetime drop count is non-zero and the core
    reports a windowed rate: a positive rate prints `N 帧/分`, a zero window
    after earlier losses prints `当前不再丢帧`. A viewer that never lost a
    frame carries no trend, and an older core without the rate carries none
    either instead of inventing one.
    """
    drops = int(session.get("egress_drops") or 0)
    rate = session.get("drop_rate_per_min")
    if drops <= 0 or rate is None:
        want = None
    else:
        if int(rate) <= 0:
            want = ("settled", DROP_SETTLED_TEXT)
        else:
            want = (str(int(rate)), f"{int(rate)} 帧/分")
    value = row.get("drop_trend")
    text = row.get("drop_trend_text") or ""
    if want is None:
        if value is not None:
            return (
                f"row prints drop trend {value!r} although /api/stats reports "
                f"egress_drops {drops} drop_rate_per_min {rate!r}"
            )
        return None
    if value is None:
        return (
            "row shows no drop trend although /api/stats reports "
            f"egress_drops {drops} drop_rate_per_min {rate!r}"
        )
    if value != want[0] or text != want[1]:
        return f"row drop trend ({value!r}, {text!r}) is not {want!r}"
    return None


def empty_problem(view: dict) -> str | None:
    """Why the card's empty-session line disagrees with the rows it lists."""
    present = bool(view.get("present"))
    rows = int(view.get("rows") or 0)
    text = str(view.get("text") or "")
    if rows > 0:
        if present:
            return (
                f"card keeps the empty-session line while listing {rows} "
                "session(s)"
            )
        return None
    if not present:
        return "card hides the empty-session line on a host with no sessions"
    if text != NO_SESSIONS_TEXT:
        return (
            f"empty-session line text {text!r} is not {NO_SESSIONS_TEXT!r}"
        )
    return None


def kick_row_problem(rows: list[dict], session_id: int,
                     label: str = KICK_LABEL) -> str | None:
    """Why the page's row for @p session_id is not kickable, or None."""
    matching = [row for row in rows if row["id"] == session_id]
    if len(matching) != 1:
        return (
            f"expected exactly one row for session {session_id}, "
            f"page shows {len(matching)} ({[row['id'] for row in rows]})"
        )
    row = matching[0]
    if row["kick_id"] != session_id:
        return (
            f"row #{session_id} carries disconnect id {row['kick_id']!r} "
            f"instead of {session_id}"
        )
    if row["kick_label"] != label:
        return (
            f"row #{session_id} disconnect button is labelled "
            f"{row['kick_label']!r}, not {label!r}"
        )
    if "desktop" not in row["text"]:
        return (
            f"row #{session_id} does not name its intent "
            f"(text {row['text']!r})"
        )
    return None


def self_test() -> int:
    good = session_rows([
        {"id": "7", "text": "#7 desktop — 0 fps", "kickLabel": KICK_LABEL,
         "kickId": "7"},
    ])
    ws_fallback = {"label": "ws", "protocol": "websocket", "path": "direct",
                   "carrier": "fallback", "reason": "quic-unavailable"}
    ws_title = "该连接的控制与文件流量走 ws，未使用 QUIC：本机没有可用的 QUIC 监听"
    quic = {"label": "quic", "protocol": "quic", "path": "direct",
            "carrier": "quic"}
    quic_title = "该连接的控制与文件流量走 QUIC（quic），与宿主控制台打印的承载一致。"
    def badge(carrier: str | None = "ws", kind: str | None = "fallback",
              title: str = ws_title):
        return session_rows([{
            "id": "7", "text": "#7 desktop", "kickLabel": KICK_LABEL,
            "kickId": "7", "carrier": carrier, "carrierKind": kind,
            "carrierTitle": title,
        }])[0]
    def chrow(channels: str | None = "video,input,files",
              channels_text: str = "画面 · 输入 · 文件",
              refused: str | None = None,
              refused_text: str = "",
              refused_title: str = ""):
        return session_rows([{
            "id": "7", "text": "#7 desktop", "kickLabel": KICK_LABEL,
            "kickId": "7", "channels": channels,
            "channelsText": channels_text, "refused": refused,
            "refusedText": refused_text, "refusedTitle": refused_title,
        }])[0]
    base_session = {
        "channels": {"video": True, "audio": False, "input": True,
                     "clipboard": False, "files": True, "chat": False,
                     "terminal": False},
        "channels_refused": [],
    }
    refused_session = {
        "channels": {"video": True, "audio": False, "input": True,
                     "clipboard": False, "files": True, "chat": False,
                     "terminal": False},
        "channels_refused": ["clipboard"],
    }
    refused_row = chrow(refused="clipboard", refused_text="未授予：剪贴板",
                        refused_title=CHANNELS_REFUSED_HINT + "：可能是远程终端开关已关闭。")
    def mrow(video: str | None = None, video_text: str = "",
             audio: str | None = None, audio_text: str = ""):
        return session_rows([{
            "id": "7", "text": "#7 desktop", "kickLabel": KICK_LABEL,
            "kickId": "7", "video": video, "videoText": video_text,
            "audio": audio, "audioText": audio_text,
        }])[0]
    video_session = {
        "channels": {"video": True, "audio": False}, "stream_frames": 12,
        "stream_bytes": 4096,
    }
    legacy_video_session = {"channels": {"video": True, "audio": False}}
    def rrow(rtt: str | None = "42", rtt_text: str = "RTT 42 ms",
             no_viewer: bool = False, no_viewer_text: str = ""):
        return session_rows([{
            "id": "7", "text": "#7 desktop", "kickLabel": KICK_LABEL,
            "kickId": "7", "rtt": rtt, "rttText": rtt_text,
            "noViewer": no_viewer, "noViewerText": no_viewer_text,
        }])[0]
    reported_session = {"viewer": {"age_ms": 350, "rtt_ms": 42}}
    unreported_session = {"viewer": {"age_ms": 0, "rtt_ms": 0}}
    def hrow(dropped: str | None = None,
             dropped_text: str = "",
             rx: str | None = None, rx_text: str = ""):
        return session_rows([{
            "id": "7", "text": "#7 desktop", "kickLabel": KICK_LABEL,
            "kickId": "7", "viewerDropped": dropped,
            "viewerDroppedText": dropped_text, "rx": rx, "rxText": rx_text,
        }])[0]
    healthy_session = {
        "viewer": {"age_ms": 350, "dropped": 0, "rx_rate": 12000},
    }
    lagging_session = {
        "viewer": {"age_ms": 350, "dropped": 1, "rx_rate": 48000},
    }
    def arow(ack: str | None = None, ack_text: str = "",
             ack_title: str = "", ack_held: str | None = None,
             cadence: str | None = None, cadence_text: str = "",
             cadence_title: str = "", cadence_lapsed: str | None = None):
        return session_rows([{
            "id": "7", "text": "#7 desktop", "kickLabel": KICK_LABEL,
            "kickId": "7", "ack": ack, "ackText": ack_text,
            "ackTitle": ack_title, "ackHeld": ack_held,
            "cadence": cadence, "cadenceText": cadence_text,
            "cadenceTitle": cadence_title, "cadenceLapsed": cadence_lapsed,
        }])[0]
    ack_session = {
        "viewer": {"age_ms": 350, "frame_ack": True, "inflight_frames": 2,
                   "ack_window": 3, "ack_interval_ms": 130,
                   "ack_age_ms": 120},
    }
    cadence_session = {
        "viewer": {"age_ms": 350, "frame_ack": True, "inflight_frames": 2,
                   "ack_window": 3, "ack_interval_ms": 130,
                   "ack_age_ms": 120},
    }
    slow_cadence_session = {
        "viewer": {"age_ms": 350, "frame_ack": True, "inflight_frames": 0,
                   "ack_window": 1, "ack_interval_ms": 1000,
                   "ack_age_ms": 2200},
    }
    lapsed_cadence_session = {
        "viewer": {"age_ms": 350, "frame_ack": True, "inflight_frames": 0,
                   "ack_window": 2, "ack_interval_ms": 400,
                   "ack_age_ms": 3500},
    }
    unmeasured_cadence_session = {
        "viewer": {"age_ms": 350, "frame_ack": True, "inflight_frames": 1,
                   "ack_window": 3, "ack_interval_ms": 0,
                   "ack_age_ms": 120},
    }
    held_session = {
        "viewer": {"age_ms": 350, "frame_ack": True, "inflight_frames": 3,
                   "ack_window": 3, "ack_interval_ms": 130},
    }
    no_ack_session = {
        "viewer": {"age_ms": 350, "frame_ack": False, "dropped": 0,
                   "rx_rate": 12000},
    }
    caught_up_session = {
        "viewer": {"age_ms": 350, "frame_ack": True, "inflight_frames": 0,
                   "ack_window": 3, "ack_interval_ms": 130},
    }
    def frow(first_frame: str | None = "185",
             first_frame_text: str = "首帧 185 ms"):
        return session_rows([{
            "id": "7", "text": "#7 desktop", "kickLabel": KICK_LABEL,
            "kickId": "7", "firstFrame": first_frame,
            "firstFrameText": first_frame_text,
        }])[0]
    framed_session = {"first_frame_ms": 185}
    unframed_session = {"first_frame_ms": 0}
    def irow(input_count: str | None = "1",
             input_text: str = "输入 1 次 · 420 ms 前",
             no_input: bool = False, no_input_text: str = ""):
        return session_rows([{
            "id": "7", "text": "#7 desktop", "kickLabel": KICK_LABEL,
            "kickId": "7", "input": input_count,
            "inputText": input_text, "noInput": no_input,
            "noInputText": no_input_text,
        }])[0]
    inputted_session = {"input_events": 1}
    quiet_session = {"input_events": 0}
    def prow(pressure: str | None = "3,614400,64",
             pressure_text: str = "累计丢帧 3 · 画面排队 600 KiB · 控制排队 64 B",
             pressure_note: str | None = None,
             pressure_note_text: str = ""):
        return session_rows([{
            "id": "7", "text": "#7 desktop", "kickLabel": KICK_LABEL,
            "kickId": "7", "pressure": pressure,
            "pressureText": pressure_text,
            "pressureNote": pressure_note,
            "pressureNoteText": pressure_note_text,
        }])[0]
    pressured_session = {
        "egress_drops": 3, "backlog_bytes": 614400,
        "control_backlog_bytes": 64,
    }
    calm_session = {
        "egress_drops": 0, "backlog_bytes": 0, "control_backlog_bytes": 0,
    }
    def trow(stale: bool = False, stale_text: str = "",
             drop_trend: str | None = None, drop_trend_text: str = ""):
        return session_rows([{
            "id": "7", "text": "#7 desktop", "kickLabel": KICK_LABEL,
            "kickId": "7", "stale": stale, "staleText": stale_text,
            "dropTrend": drop_trend, "dropTrendText": drop_trend_text,
        }])[0]
    stale_session = {"viewer": {"age_ms": 7500}}
    fresh_session = {"viewer": {"age_ms": 350}}
    dropping_session = {
        "egress_drops": 3, "drop_rate_per_min": 120,
    }
    settled_session = {
        "egress_drops": 40, "drop_rate_per_min": 0,
    }
    rate_missing_session = {
        "egress_drops": 3,
    }
    def srow(stream: str | None = "VP9,8200",
             stream_text: str = "VP9 · 8.2 Mbps"):
        return session_rows([{
            "id": "7", "text": "#7 desktop", "kickLabel": KICK_LABEL,
            "kickId": "7", "stream": stream, "streamText": stream_text,
        }])[0]
    streamed_session = {"stream_codec": "vp9", "stream_kbps": 8200}
    rated_session = {"stream_codec": "vp9"}
    tiled_session = {"stream_codec": "none"}
    audio_session = {
        "channels": {"video": False, "audio": True}, "audio_packets": 20,
        "audio_bytes": 19200, "audio_kbps": 30,
    }
    frame_good = {
        FRAME_AGE_LABEL: {
            "value": "420 ms",
            "title": "最近一次读屏在 30 ms 前，窗口内跳过 3 个采样。",
        }
    }
    live_metrics = {
        LIVENESS_LABEL: {"value": "出帧中", "title": LIVENESS_HINT},
    }
    age_pipeline = {"since_frame_ms": 500, "state": "live"}
    audio_up = {
        "available": True, "backend": "pipewire", "quality": "balanced",
        "sample_rate": 24000, "channels": 1, "listeners": 0, "kbps": 0,
    }
    audio_good_metrics = {
        AUDIO_LABEL: {
            "value": "24 kHz · 单声道 · 0 路收听",
            "title": AUDIO_BACKEND_PREFIX + "pipewire",
        },
        AUDIO_BITRATE_LABEL: {"value": "—"},
        AUDIO_QUALITY_LABEL: {"value": "均衡"},
    }
    capture_xcb = {
        "damage": "xcb", "full_grabs": 3, "rect_grabs": 7,
        "tile_scan": 6, "tile_total": 135,
    }
    capture_xcb_metrics = {
        CAPTURE_PATH_LABEL: {
            "value": "damage 订阅",
            "title": CAPTURE_PATH_HINT.format(full=3, rect=7, scan=6, total=135),
        }
    }
    capture_dxgi = {
        "damage": "dxgi", "full_grabs": 4, "tile_scan": 20, "tile_total": 64,
    }
    capture_dxgi_metrics = {
        CAPTURE_PATH_LABEL: {
            "value": "DXGI 脏矩形",
            "title": CAPTURE_PATH_HINT_DXGI.format(full=4, scan=20, total=64),
        }
    }
    capture_spread = {
        "damage": "timer-only", "full_grabs": 2, "rect_grabs": 0,
        "tile_scan": 12, "tile_total": 135,
        "damage_rects": 3, "damage_area": 480000,
    }
    capture_spread_metrics = {
        CAPTURE_PATH_LABEL: {
            "value": "定时采样",
            "title": CAPTURE_PATH_HINT.format(full=2, rect=0, scan=12, total=135)
            + CAPTURE_PATH_SPREAD.format(rects=3, area=480000),
        }
    }
    encode_good = {ENCODE_P95_LABEL: {"value": "1.2 ms"}}
    encode_pipeline = {
        "measured": True, "encode_p95_us": 1234, "grabs": 0,
    }
    send_good = {
        SEND_LATENCY_LABEL: {
            "value": "3.4 ms",
            "title": SEND_LATENCY_HINT,
        }
    }
    send_pipeline = {
        "measured": True, "age_p95_us": 3400, "encode_p95_us": 1234,
    }
    grab_good = {
        GRAB_P95_LABEL: {
            "value": "2.5 ms",
            "title": GRAB_HINT.format(value=40, max="7.4", skipped=3),
        }
    }
    grab_pipeline = {
        "measured": True, "grabs": 40, "grab_p95_us": 2500,
        "grab_max_us": 7400, "grab_skips": 3,
    }
    keyframes_good = {
        KEYFRAMES_LABEL: {
            "value": "3/58",
            "title": KEYFRAMES_HINT.format(frames=58, keyframes=3),
        }
    }
    keyframes_capture = {"frames": 58, "keyframes": 3}
    keyframes_stale_capture = {"frames": 70, "keyframes": 4}
    queue_good = {QUEUE_LABEL: {"value": "3", "title": "3"}}
    queue_pipeline = {"measured": True, "queue_depth": 3}
    memory_good = {
        MEMORY_LABEL: {
            "value": "46 MiB",
            "title": MEMORY_HINT_PREFIX + "48 MiB",
        }
    }
    memory_totals = {
        "rss_bytes": 46 * 1024 * 1024,
        "rss_peak_bytes": 48 * 1024 * 1024,
    }
    uptime_good = {UPTIME_LABEL: {"value": "3m 12s", "title": "3m 12s"}}
    uptime_totals = {"uptime_ms": 192500}
    capture_backend_good = {
        BACKEND_LABEL: {
            "value": "x11-shm",
            "title": CAPTURE_BACKEND_HINT_PREFIX + "x11-shm",
        }
    }
    capture_backend_stats = {
        "backend": "x11-shm", "available": True, "running": True,
    }
    capture_backend_stopped = {
        BACKEND_LABEL: {
            "value": "x11-shm" + CAPTURE_STOPPED_SUFFIX,
            "title": CAPTURE_BACKEND_HINT_PREFIX + "x11-shm",
        }
    }
    capture_backend_fallback = {
        BACKEND_LABEL: {
            "value": "synthetic",
            "title": "capture disabled by configuration",
        }
    }
    input_backend_good = {
        INPUT_BACKEND_LABEL: {"value": "x11-xtest", "title": "x11-xtest"}
    }
    input_backend_stats = {"backend": "x11-xtest", "available": True}
    input_backend_unavailable = {
        INPUT_BACKEND_LABEL: {
            "value": "none" + INPUT_UNAVAILABLE_SUFFIX,
            "title": "input disabled by configuration",
        }
    }
    input_backend_note = {
        "backend": "none", "available": False,
        "note": "input disabled by configuration",
    }
    silent_session = {
        "channels": {"video": False, "audio": True}, "audio_packets": 20,
        "audio_bytes": 19200, "audio_kbps": 0,
    }
    checks = [
        (kick_row_problem(good, 7) is None,
         "a row with the kick button labelled for its own id passes"),
        (kick_row_problem([], 7) is not None,
         "a missing row is refused"),
        (kick_row_problem(session_rows([
            {"id": "7", "text": "#7 desktop", "kickLabel": KICK_LABEL,
             "kickId": "8"},
        ]), 7) is not None,
         "a row whose button kicks another id is refused"),
        (kick_row_problem(session_rows([
            {"id": "7", "text": "#7 desktop", "kickLabel": "close",
             "kickId": "7"},
        ]), 7) is not None,
         "a row without the disconnect label is refused"),
        (kick_row_problem(session_rows([
            {"id": "7", "text": "#7 —", "kickLabel": KICK_LABEL,
             "kickId": "7"},
        ]), 7) is not None,
         "a row that does not name its intent is refused"),
        (session_rows([{"id": "junk", "kickId": "7"}]) == [],
         "a malformed row is skipped instead of raising"),
        (carrier_problem(badge(), ws_fallback) is None,
         "a fallback carrier badge names the host's label and reason"),
        (carrier_problem(badge(carrier="quic"), ws_fallback) is not None,
         "a badge naming another carrier is refused"),
        (carrier_problem(badge(kind="quic"), ws_fallback) is not None,
         "a fallback marked as quic is refused"),
        (carrier_problem(badge(title="该连接走 ws"), ws_fallback) is not None,
         "a fallback badge without the reason in its hover text is refused"),
        (carrier_problem(badge(carrier="quic", kind="quic",
                               title=quic_title), quic) is None,
         "a QUIC badge matches its label"),
        (carrier_problem(badge(carrier=None, kind=None, title=""), None)
         is None,
         "a core that reports no carrier shows no badge and passes"),
        (carrier_problem(badge(), None) is not None,
         "a badge on a core that reports no carrier is refused"),
        (channel_problem(chrow(), base_session) is None,
         "a row listing the granted channels in host order passes"),
        (channel_problem(chrow(channels="video,input"), base_session)
         is not None,
         "a row missing a granted channel is refused"),
        (channel_problem(chrow(channels=None, channels_text=""), base_session)
         is not None,
         "a row without a channel list is refused"),
        (channel_problem(chrow(channels="", channels_text="未协商通道"),
                         {"channels": {}, "channels_refused": []}) is None,
         "a session with no granted channel says so instead of blank"),
        (channel_problem(refused_row, refused_session) is None,
         "a refused channel is named with the host's own hint"),
        (channel_problem(chrow(), refused_session) is not None,
         "a row that omits the refused channel is refused"),
        (channel_problem(chrow(refused="clipboard",
                               refused_text="未授予：剪贴板"),
                         refused_session) is not None,
         "a refused channel without the gate hint in its hover is refused"),
        (channel_problem(chrow(refused="clipboard", refused_text="剪贴板",
                               refused_title=CHANNELS_REFUSED_HINT),
                         refused_session) is not None,
         "a refused channel printed without its label is refused"),
        (channel_problem(refused_row, base_session) is not None,
         "a row naming refused channels the host never refused is refused"),
        (media_problem(mrow(video="12,4096",
                            video_text="视频流 12 帧 · 4 KiB"),
                       video_session) is None,
         "a row counting video frames and bytes like /api/stats passes"),
        (media_problem(mrow(video="11,4096",
                            video_text="视频流 11 帧 · 4 KiB"),
                       video_session) is not None,
         "a video frame count that disagrees with /api/stats is refused"),
        (media_problem(mrow(video="12,4096",
                            video_text="视频流 12 帧 · 4 KB"),
                       video_session) is not None,
         "a video byte total printed in the wrong unit is refused"),
        (media_problem(mrow(video="12,4096",
                            video_text="视频流 12 帧 · 4 KiB"),
                       audio_session) is not None,
         "a video traffic line on a session without video is refused"),
        (media_problem(mrow(), legacy_video_session) is None,
         "a core that does not report video totals shows none and passes"),
        (media_problem(mrow(), {"channels": {"video": True, "audio": False},
                                "stream_frames": 0, "stream_bytes": 0})
         is None,
         "a viewer on tiled frames (no low-delay stream) shows no stream line"),
        (media_problem(mrow(video="1,512",
                            video_text="视频流 1 帧 · 512 B"),
                       legacy_video_session) is not None,
         "video traffic on a core that reports no totals is refused"),
        (media_problem(mrow(audio="20,19200",
                            audio_text="音频 20 包 · 19 KiB · 30 kbps"),
                       audio_session) is None,
         "an audio line names its packets, bytes and rate like /api/stats"),
        (media_problem(mrow(audio="20,19200",
                            audio_text="音频 20 包 · 19 KiB"),
                       audio_session) is not None,
         "an audio line missing the current rate is refused"),
        (media_problem(mrow(audio="20,19200",
                            audio_text="音频 20 包 · 19 KiB · 当前静音"),
                       silent_session) is None,
         "an audio channel gated on silence says so instead of 0 kbps"),
        (media_problem(mrow(audio="20,19200",
                            audio_text="音频 20 包 · 19 KiB · 30 kbps"),
                       video_session) is not None,
         "an audio traffic line on a session without audio is refused"),
        (session_rows([{"id": "7", "text": "#7", "kickLabel": KICK_LABEL,
                        "kickId": "7", "video": "12"}]) == [],
         "a malformed traffic pair is skipped instead of raising"),
        (rtt_problem(rrow(), reported_session) is None,
         "a row printing the viewer's reported RTT in ms passes"),
        (rtt_problem(rrow(rtt=None, rtt_text=""), reported_session)
         is not None,
         "a row without RTT after a viewer report is refused"),
        (rtt_problem(rrow(rtt="43"), reported_session) is not None,
         "a row RTT that disagrees with /api/stats is refused"),
        (rtt_problem(rrow(rtt_text="42 ms"), reported_session) is not None,
         "a row RTT printed without its unit label is refused"),
        (rtt_problem(rrow(no_viewer=True, no_viewer_text=NO_VIEWER_TEXT),
                     reported_session) is not None,
         "a row keeping the no-viewer placeholder after a report is refused"),
        (rtt_problem(rrow(), unreported_session) is not None,
         "a row printing RTT before the viewer reported is refused"),
        (rtt_problem(rrow(rtt=None, rtt_text=""), unreported_session)
         is not None,
         "a row without the no-viewer placeholder before a report is refused"),
        (rtt_problem(rrow(rtt=None, rtt_text="", no_viewer=True,
                          no_viewer_text="无上报"), unreported_session)
         is not None,
         "a no-viewer placeholder with another word than the full card is refused"),
        (rtt_problem(rrow(rtt=None, rtt_text="", no_viewer=True,
                          no_viewer_text=NO_VIEWER_TEXT), unreported_session)
         is None,
         "a session with no viewer report shows 暂无客户端上报 and passes"),
        (viewer_health_problem(hrow(rx="12000", rx_text="接收 12 KiB/s"),
                               healthy_session) is None,
         "a healthy viewer report names its receive rate and hides zero drops"),
        (viewer_health_problem(hrow(dropped="1",
                                    dropped_text="查看端丢弃 1 帧",
                                    rx="48000", rx_text="接收 47 KiB/s"),
                               lagging_session) is None,
         "a lagging viewer report names its drops and receive rate"),
        (viewer_health_problem(hrow(rx="12000", rx_text="接收 12 KiB/s"),
                               lagging_session) is not None,
         "a row hiding the viewer's reported drops is refused"),
        (viewer_health_problem(hrow(dropped="2",
                                    dropped_text="查看端丢弃 2 帧",
                                    rx="48000", rx_text="接收 47 KiB/s"),
                               lagging_session) is not None,
         "a row viewer drop count ahead of /api/stats is refused"),
        (viewer_health_problem(hrow(dropped="1", dropped_text="丢帧 1",
                                    rx="48000", rx_text="接收 47 KiB/s"),
                               lagging_session) is not None,
         "viewer drop text in another wording than the full card is refused"),
        (viewer_health_problem(hrow(dropped="1",
                                    dropped_text="查看端丢弃 1 帧",
                                    rx="48000", rx_text="接收 48000 B/s"),
                               lagging_session) is not None,
         "viewer receive rate in raw bytes instead of the shared unit is refused"),
        (viewer_health_problem(hrow(dropped="1",
                                    dropped_text="查看端丢弃 1 帧",
                                    rx="48000", rx_text="接收 47 KiB/s"),
                               healthy_session) is not None,
         "a row printing viewer drops on a viewer that dropped none is refused"),
        (viewer_health_problem(hrow(), healthy_session) is not None,
         "a row hiding the viewer's receive rate is refused"),
        (viewer_health_problem(hrow(rx="12000", rx_text="接收 12 KiB/s"),
                               unreported_session) is not None,
         "a row printing a receive rate before the viewer reported is refused"),
        (viewer_health_problem(hrow(dropped="1",
                                    dropped_text="查看端丢弃 1 帧",
                                    rx="12000", rx_text="接收 12 KiB/s"),
                               unreported_session) is not None,
         "a row printing viewer drops before the viewer reported is refused"),
        (viewer_health_problem(hrow(), unreported_session) is None,
         "a session with no viewer report names no drops or receive rate"),
        (viewer_ack_problem(
            arow("2/3", ACK_BACKLOG_TEXT.format(inflight=2, window=3),
                 ACK_BACKLOG_HINT.format(inflight=2, window=3), "0"),
            ack_session) is None,
         "the row shows unpainted frames against the acknowledgement window"),
        (viewer_ack_problem(
            arow("3/3", ACK_BACKLOG_TEXT.format(inflight=3, window=3),
                 ACK_BACKLOG_HINT.format(inflight=3, window=3), "1"),
            held_session) is None,
         "reaching the window is marked as held"),
        (viewer_ack_problem(
            arow("1/3", ACK_BACKLOG_TEXT.format(inflight=1, window=3),
                 ACK_BACKLOG_HINT.format(inflight=1, window=3), "0"),
            ack_session) is not None,
         "an unpainted count disagreeing with /api/stats is refused"),
        (viewer_ack_problem(
            arow("2/3", ACK_BACKLOG_TEXT.format(inflight=2, window=3),
                 ACK_BACKLOG_HINT.format(inflight=2, window=9), "0"),
            ack_session) is not None,
         "an unpainted hover stating another window is refused"),
        (viewer_ack_problem(
            arow("2/3", ACK_BACKLOG_TEXT.format(inflight=2, window=3),
                 "2/3", "0"),
            ack_session) is not None,
         "an unpainted hover missing the explanation is refused"),
        (viewer_ack_problem(
            arow("2/3", ACK_BACKLOG_TEXT.format(inflight=2, window=3),
                 ACK_BACKLOG_HINT.format(inflight=2, window=3), "1"),
            ack_session) is not None,
         "an unpainted row marked held below its window is refused"),
        (viewer_ack_problem(
            arow("2", ACK_BACKLOG_TEXT.format(inflight=2, window=3),
                 ACK_BACKLOG_HINT.format(inflight=2, window=3), "0"),
            ack_session) is not None,
         "an unpainted value that is not an inflight/window pair is refused"),
        (viewer_ack_problem(arow(), ack_session) is not None,
         "a missing unpainted row on a reporting viewer is refused"),
        (viewer_ack_problem(
            arow("2/3", ACK_BACKLOG_TEXT.format(inflight=2, window=3),
                 ACK_BACKLOG_HINT.format(inflight=2, window=3), "0"),
            no_ack_session) is not None,
         "an unpainted row on a viewer that sends no acks is refused"),
        (viewer_ack_problem(arow(), no_ack_session) is None,
         "a viewer that sends no acks hides the row and passes"),
        (viewer_ack_problem(
            arow("1/3", ACK_BACKLOG_TEXT.format(inflight=1, window=3),
                 ACK_BACKLOG_HINT.format(inflight=1, window=3), "0"),
            caught_up_session) is not None,
         "an unpainted row on a viewer that painted everything is refused"),
        (viewer_ack_problem(arow(), caught_up_session) is None,
         "a viewer with nothing unpainted hides the row and passes"),
        (viewer_ack_problem(arow(), {"viewer": {"age_ms": 350}}) is None,
         "a core without acknowledgement fields hides the row and passes"),
        (viewer_ack_cadence_problem(
            arow(cadence="130,120",
                 cadence_text=ACK_CADENCE_TEXT.format(
                     interval="130 ms", age="120 ms"),
                 cadence_title=ACK_CADENCE_HINT.format(
                     interval="130 ms", age="120 ms", window=3),
                 cadence_lapsed="0"),
            cadence_session) is None,
         "the row shows the acknowledgement interval and freshness"),
        (viewer_ack_cadence_problem(
            arow(cadence="1000,2200",
                 cadence_text=ACK_CADENCE_TEXT.format(
                     interval="1.0 s", age="2.2 s"),
                 cadence_title=ACK_CADENCE_HINT.format(
                     interval="1.0 s", age="2.2 s", window=1),
                 cadence_lapsed="0"),
            slow_cadence_session) is None,
         "a slow painter's narrowed window names the interval that narrowed it"),
        (viewer_ack_cadence_problem(
            arow(cadence="400,3500",
                 cadence_text=ACK_CADENCE_TEXT.format(
                     interval="400 ms", age="3.5 s"),
                 cadence_title=ACK_CADENCE_HINT.format(
                     interval="400 ms", age="3.5 s", window=2),
                 cadence_lapsed="1"),
            lapsed_cadence_session) is None,
         "an acknowledgement past the stale window is marked lapsed"),
        (viewer_ack_cadence_problem(
            arow(cadence="130,120",
                 cadence_text=ACK_CADENCE_TEXT.format(
                     interval="130 ms", age="120 ms"),
                 cadence_title=ACK_CADENCE_HINT.format(
                     interval="130 ms", age="120 ms", window=3),
                 cadence_lapsed="0"),
            ack_session) is None,
         "a session with unpainted pictures and cadence shows both"),
        (viewer_ack_cadence_problem(
            arow(cadence="130,120",
                 cadence_text=ACK_CADENCE_TEXT.format(
                     interval="130 ms", age="120 ms"),
                 cadence_title=ACK_CADENCE_HINT.format(
                     interval="130 ms", age="120 ms", window=3),
                 cadence_lapsed="0"),
            {"viewer": {"age_ms": 350, "frame_ack": True}}) is not None,
         "a cadence line without a measured interval is refused"),
        (viewer_ack_cadence_problem(
            arow(cadence="130,120",
                 cadence_text=ACK_CADENCE_TEXT.format(
                     interval="130 ms", age="120 ms"),
                 cadence_title=ACK_CADENCE_HINT.format(
                     interval="130 ms", age="120 ms", window=3),
                 cadence_lapsed="0"),
            unmeasured_cadence_session) is not None,
         "a cadence line before two acknowledgements is refused"),
        (viewer_ack_cadence_problem(
            arow(cadence="130,120",
                 cadence_text=ACK_CADENCE_TEXT.format(
                     interval="130 ms", age="120 ms"),
                 cadence_title=ACK_CADENCE_HINT.format(
                     interval="130 ms", age="120 ms", window=3),
                 cadence_lapsed="0"),
            no_ack_session) is not None,
         "a cadence line on a viewer that sends no acks is refused"),
        (viewer_ack_cadence_problem(arow(), no_ack_session) is None,
         "a viewer that sends no acks hides the cadence and passes"),
        (viewer_ack_cadence_problem(arow(), unmeasured_cadence_session) is None,
         "a viewer with one acknowledgement hides the cadence and passes"),
        (viewer_ack_cadence_problem(arow(), {"viewer": {"age_ms": 350}})
         is None,
         "a core without cadence fields hides the cadence and passes"),
        (first_frame_problem(frow(), framed_session) is None,
         "a row printing the host's first frame latency in ms passes"),
        (first_frame_problem(frow(first_frame=None, first_frame_text=""),
                             framed_session) is not None,
         "a row without first frame latency after a frame is refused"),
        (first_frame_problem(frow(first_frame="186", first_frame_text="首帧 186 ms"),
                             framed_session) is not None,
         "a row first frame that disagrees with /api/stats is refused"),
        (first_frame_problem(frow(first_frame_text="185 ms"), framed_session)
         is not None,
         "a row first frame printed without its label is refused"),
        (first_frame_problem(frow(), unframed_session) is not None,
         "a row printing first frame latency before any frame is refused"),
        (first_frame_problem(frow(first_frame=None, first_frame_text=""),
                             unframed_session) is None,
         "a session with no frame sent shows no first frame line and passes"),
        (input_problem(irow(), inputted_session) is None,
         "a row counting input events and age since the last one passes"),
        (input_problem(irow(input_count=None, input_text=""),
                       inputted_session) is not None,
         "a row without input activity after the viewer sent one is refused"),
        (input_problem(irow(input_count="2",
                            input_text="输入 2 次 · 420 ms 前"),
                       inputted_session) is not None,
         "a row input count ahead of /api/stats is refused"),
        (input_problem(irow(input_text="输入 1 次 前"), inputted_session)
         is not None,
         "a row input line without the age since the last event is refused"),
        (input_problem(irow(input_text="输入 2 次 · 420 ms 前"),
                       inputted_session) is not None,
         "a row input text naming another count than its badge is refused"),
        (input_problem(irow(), quiet_session) is not None,
         "a row printing input activity before any event is refused"),
        (input_problem(irow(input_count=None, input_text=""), quiet_session)
         is not None,
         "a quiet row without the no-input placeholder is refused"),
        (input_problem(irow(input_count=None, input_text="",
                            no_input=True, no_input_text=NO_INPUT_TEXT),
                       quiet_session) is None,
         "a session with no input sent shows 暂无输入 and passes"),
        (input_problem(irow(input_count=None, input_text="",
                            no_input=True, no_input_text="无输入"),
                       quiet_session) is not None,
         "a no-input placeholder with another word than the full card is refused"),
        (input_problem(irow(no_input=True, no_input_text=NO_INPUT_TEXT),
                       inputted_session) is not None,
         "a row keeping the no-input placeholder after events is refused"),
        (empty_problem({"present": True, "text": NO_SESSIONS_TEXT,
                        "rows": 0}) is None,
         "an empty host prints 当前没有连接。 and passes"),
        (empty_problem({"present": False, "text": "", "rows": 0})
         is not None,
         "an empty host without the empty-session line is refused"),
        (empty_problem({"present": True, "text": "无会话", "rows": 0})
         is not None,
         "an empty-session line with another word than the full card is refused"),
        (empty_problem({"present": True, "text": NO_SESSIONS_TEXT,
                        "rows": 1}) is not None,
         "an empty-session line kept beside a listed row is refused"),
        (pressure_problem(prow(), pressured_session) is None,
         "a row carrying the three pressure counts passes"),
        (pressure_problem(prow(pressure=None, pressure_text=""),
                          pressured_session) is not None,
         "a row without pressure counts after the host reports some is refused"),
        (pressure_problem(prow(pressure="2,614400,64",
                               pressure_text="累计丢帧 3 · 画面排队 600 KiB · 控制排队 64 B"),
                          pressured_session) is not None,
         "a row whose drop count is behind /api/stats is refused"),
        (pressure_problem(prow(pressure="3,614400,64",
                               pressure_text="累计丢帧 3 · 画面排队 600 KiB"),
                          pressured_session) is not None,
         "a row pressure line missing the control backlog is refused"),
        (pressure_problem(prow(pressure=None, pressure_text=""),
                          calm_session) is None,
         "a session with no pressure shows no pressure line and passes"),
        (pressure_problem(prow(), calm_session) is not None,
         "a row printing pressure counts on a calm session is refused"),
        (live_pressure_problem(prow(pressure="0,493,0",
                                    pressure_text="累计丢帧 0 · 画面排队 0 KiB · 控制排队 0 B"),
                               {"egress_drops": 0, "backlog_bytes": 1906,
                                "control_backlog_bytes": 0}) is None,
         "a live row whose queue lags the host's next reading passes"),
        (live_pressure_problem(prow(pressure="4,493,0",
                                    pressure_text="累计丢帧 4 · 画面排队 0 KiB · 控制排队 0 B"),
                               {"egress_drops": 3, "backlog_bytes": 1906,
                                "control_backlog_bytes": 0}) is not None,
         "a live row whose drop count runs ahead of /api/stats is refused"),
        (live_pressure_problem(prow(pressure=None, pressure_text=""),
                               {"egress_drops": 0, "backlog_bytes": 1906,
                                "control_backlog_bytes": 0}) is not None,
         "a live row with no pressure line while the host holds a backlog "
         "is refused"),
        (pressure_note_problem(prow(pressure_note=None),
                               calm_session) is None,
         "a healthy session carries no pressure note"),
        (pressure_note_problem(prow(pressure_note="drops",
                                    pressure_note_text="已丢弃 3 帧"),
                               calm_session) is not None,
         "a pressure note on a healthy session is refused"),
        (pressure_note_problem(prow(pressure_note="drops",
                                    pressure_note_text="每分钟丢 120 帧"),
                               {**calm_session, "egress_drops": 3,
                                "drop_rate_per_min": 120}) is None,
         "a live drop rate names the per-minute rate"),
        (pressure_note_problem(prow(pressure_note="drops",
                                    pressure_note_text="已丢弃 3 帧"),
                               pressured_session) is None,
         "a lifetime drop count with no windowed rate names the count"),
        (pressure_note_problem(prow(pressure_note="control",
                                    pressure_note_text="控制通道排队 64 字节"),
                               {"egress_drops": 0, "backlog_bytes": 614400,
                                "control_backlog_bytes": 64}) is None,
         "a control backlog names the reliable-channel bytes"),
        (pressure_note_problem(
            prow(pressure_note="queue",
                 pressure_note_text="画面排队 600 KiB"),
            {"egress_drops": 0, "backlog_bytes": 600 * 1024,
             "control_backlog_bytes": 0}) is None,
         "a video backlog names the rounded queue KiB"),
        (pressure_note_problem(
            prow(pressure_note="queue",
                 pressure_note_text="画面排队 999 KiB"),
            {"backlog_bytes": 1024 * 1024 - 1}) is not None,
         "a queue note that contradicts its own rounding is refused"),
        (pressure_note_problem(
            prow(pressure_note="queue",
                 pressure_note_text="画面排队 3 KiB"),
            pressured_session) is not None,
         "a lower-ranked queue note where frames were dropped is refused"),
        (pressure_note_problem(
            prow(pressure_note="drops",
                 pressure_note_text="累计丢帧 3"),
            pressured_session) is not None,
         "a pressure note in another wording than the full card is refused"),
        (pressure_note_problem(prow(pressure_note=None),
                               pressured_session) is not None,
         "a pressured session without a note is refused"),
        (pressure_note_problem(
            prow(pressure_note="drops",
                 pressure_note_text="已丢弃 40 帧"),
            {"egress_drops": 40, "backlog_bytes": 1906,
             "control_backlog_bytes": 0, "drop_rate_per_min": 0}) is not None,
         "a drop verdict after the window settled is refused"),
        (stale_problem(trow(), fresh_session) is None,
         "a fresh viewer carries no stale marker and passes"),
        (stale_problem(trow(stale=True, stale_text=STALE_TEXT),
                       stale_session) is None,
         "a viewer silent past six seconds is marked stale"),
        (stale_problem(trow(), stale_session) is not None,
         "a silent viewer with no stale marker is refused"),
        (stale_problem(trow(stale=True, stale_text=STALE_TEXT),
                       fresh_session) is not None,
         "a fresh viewer marked stale is refused"),
        (stale_problem(trow(stale=True, stale_text="过期"),
                       stale_session) is not None,
         "a stale marker with another word than the full card is refused"),
        (drop_trend_problem(trow(), calm_session) is None,
         "a viewer with no drops carries no drop trend and passes"),
        (drop_trend_problem(trow(), rate_missing_session) is None,
         "an older core without a windowed rate shows no drop trend"),
        (drop_trend_problem(trow(drop_trend="120",
                                 drop_trend_text="120 帧/分"),
                            dropping_session) is None,
         "a viewer still losing frames prints the host's per-minute rate"),
        (drop_trend_problem(trow(drop_trend="settled",
                                 drop_trend_text=DROP_SETTLED_TEXT),
                            settled_session) is None,
         "a viewer whose lifetime drops are settled says so"),
        (drop_trend_problem(trow(), dropping_session) is not None,
         "a dropping viewer with no rate line is refused"),
        (drop_trend_problem(trow(drop_trend="settled",
                                 drop_trend_text=DROP_SETTLED_TEXT),
                            dropping_session) is not None,
         "a dropping viewer shown as settled is refused"),
        (drop_trend_problem(trow(drop_trend="0",
                                 drop_trend_text="0 帧/分"),
                            calm_session) is not None,
         "a calm session printing a drop trend is refused"),
        (stream_problem(srow(), streamed_session) is None,
         "a row naming the stream codec and its current rate passes"),
        (stream_problem(srow(stream=None, stream_text=""), streamed_session)
         is not None,
         "a row without the stream rung after the host names a codec is "
         "refused"),
        (stream_problem(srow(stream="H.264,8200",
                             stream_text="H.264 · 8.2 Mbps"),
                        streamed_session) is not None,
         "a row naming another codec than /api/stats is refused"),
        (stream_problem(srow(stream="VP9,9000",
                             stream_text="VP9 · 9.0 Mbps"),
                        streamed_session) is not None,
         "a row stream rate that disagrees with /api/stats is refused"),
        (stream_problem(srow(stream="VP9,8200",
                             stream_text="VP9 8.2 Mbps"),
                        streamed_session) is not None,
         "a row stream text not matching the codec-and-rate wording is "
         "refused"),
        (stream_problem(srow(stream="VP9,", stream_text="VP9"),
                        rated_session) is None,
         "a stream before its first rate window prints only the codec and "
         "passes"),
        (stream_problem(srow(stream=None, stream_text=""), tiled_session)
         is None,
         "a viewer on tiles shows no stream rung and passes"),
        (stream_problem(srow(), rated_session) is not None,
         "a row printing a stream rate before /api/stats reports one is "
         "refused"),
        (stream_problem(srow(), tiled_session) is not None,
         "a row printing a stream rung on a session with no codec is refused"),
        (live_stream_problem(srow(stream="VP9,7900",
                                  stream_text="VP9 · 7.9 Mbps"),
                             streamed_session) is None,
         "a live row whose rate lags the host's last window passes"),
        (live_stream_problem(srow(stream=None, stream_text=""),
                             streamed_session) is not None,
         "a live row without the stream rung on a streaming session is "
         "refused"),
        (live_stream_problem(srow(stream="H.264,8200",
                                  stream_text="H.264 · 8.2 Mbps"),
                             streamed_session) is not None,
         "a live row naming another codec is refused"),
        (live_stream_problem(srow(stream="VP9,", stream_text="VP9"),
                             streamed_session) is not None,
         "a live row without the current rate after the host reports one is "
         "refused"),
        (session_rows([{"id": "7", "text": "#7", "kickLabel": KICK_LABEL,
                        "kickId": "7", "stream": "VP9"}]) == [],
         "a malformed codec/rate pair is skipped instead of raising"),
        (frame_age_problem(frame_good, age_pipeline) is None,
         "a frame age within one poll of /api/stats passes"),
        (frame_age_problem(
            {FRAME_AGE_LABEL: {
                "value": "12.4 s",
                "title": frame_good[FRAME_AGE_LABEL]["title"],
            }}, age_pipeline) is not None,
         "a frame age far behind /api/stats is refused"),
        (frame_age_problem({}, age_pipeline) is not None,
         "a missing frame age row on a reporting core is refused"),
        (frame_age_problem(frame_good, {}) is not None,
         "a frame age row on a core without since_frame_ms is refused"),
        (frame_age_problem({}, {}) is None,
         "a core without since_frame_ms hides the frame age row and passes"),
        (frame_age_problem(
            {FRAME_AGE_LABEL: {
                "value": "soon",
                "title": frame_good[FRAME_AGE_LABEL]["title"],
            }}, age_pipeline) is not None,
         "a frame age that is not an inputAgo duration is refused"),
        (frame_age_problem(
            {FRAME_AGE_LABEL: {"value": "420 ms", "title": "420 ms"}},
            age_pipeline) is not None,
         "a frame age hover text without the read age is refused"),
        (liveness_problem(live_metrics, age_pipeline) is None,
         "the capture state row prints the host's own word and hint"),
        (liveness_problem(
            {LIVENESS_LABEL: {"value": "静止", "title": LIVENESS_HINT}},
            age_pipeline) is not None,
         "a capture state naming another state is refused"),
        (liveness_problem({}, age_pipeline) is not None,
         "a missing capture state row on a reporting core is refused"),
        (liveness_problem({}, {}) is None,
         "a core without a capture state hides the row and passes"),
        (liveness_problem(
            {LIVENESS_LABEL: {"value": "出帧中", "title": "x"}},
            age_pipeline) is not None,
         "a capture state row without the shared hint is refused"),
        (liveness_problem(live_metrics, {"state": "sleeping"}) is not None,
         "an unknown host capture state is refused"),
        (liveness_problem(live_metrics, {}) is not None,
         "a capture state row on a core without state is refused"),
        (audio_problem(audio_good_metrics, audio_up) is None,
         "the audio rows print the hub format, listeners, bitrate and profile"),
        (audio_problem(
            {**audio_good_metrics,
             AUDIO_LABEL: {"value": "48 kHz · 立体声 · 0 路收听",
                           "title": AUDIO_BACKEND_PREFIX + "pipewire"}},
            audio_up) is not None,
         "an audio row whose format disagrees with /api/stats is refused"),
        (audio_problem(
            {**audio_good_metrics,
             AUDIO_LABEL: {"value": audio_good_metrics[AUDIO_LABEL]["value"],
                           "title": audio_good_metrics[AUDIO_LABEL]["value"]}},
            audio_up) is not None,
         "an available audio row without the backend hover text is refused"),
        (audio_problem(
            {**audio_good_metrics,
             AUDIO_BITRATE_LABEL: {"value": "48 kbps"}},
            audio_up) is not None,
         "an audio bitrate row disagreeing with /api/stats is refused"),
        (audio_problem(
            {AUDIO_LABEL: audio_good_metrics[AUDIO_LABEL],
             AUDIO_BITRATE_LABEL: audio_good_metrics[AUDIO_BITRATE_LABEL],
             AUDIO_QUALITY_LABEL: {"value": "高"}},
            audio_up) is not None,
         "an audio quality row disagreeing with /api/stats is refused"),
        (audio_problem(
            {AUDIO_LABEL: audio_good_metrics[AUDIO_LABEL],
             AUDIO_BITRATE_LABEL: audio_good_metrics[AUDIO_BITRATE_LABEL]},
            audio_up) is not None,
         "a missing audio quality row when /api/stats reports a profile is "
         "refused"),
        (audio_problem(
            {AUDIO_LABEL: {"value": "24 kHz · 单声道 · 1 路收听",
                           "title": AUDIO_BACKEND_PREFIX + "pulse"},
             AUDIO_BITRATE_LABEL: {"value": "63 kbps"}},
            {"available": True, "backend": "pulse", "quality": "unknown",
             "sample_rate": 24000, "channels": 1, "listeners": 1,
             "kbps": 63}) is None,
         "an available hub without a known profile hides the quality row and "
         "passes"),
        (audio_problem(
            {AUDIO_LABEL: {"value": AUDIO_OFF, "title": "no default output"},
             AUDIO_BITRATE_LABEL: {"value": "—"}},
            {"available": False, "note": "no default output"}) is not None,
         "audio bitrate printed while the hub is unavailable is refused"),
        (audio_problem(
            {AUDIO_LABEL: {"value": AUDIO_OFF, "title": AUDIO_OFF}},
            {"available": False}) is None,
         "an unavailable hub says so and passes without a note"),
        (audio_problem(
            {AUDIO_LABEL: {"value": "可用", "title": "no default output"}},
            {"available": False, "note": "no default output"}) is not None,
         "an unavailable hub that does not say off is refused"),
        (audio_problem(
            {AUDIO_LABEL: {"value": AUDIO_OFF, "title": "stale reason"}},
            {"available": False, "note": "no default output"}) is not None,
         "an unavailable hub whose hover text disagrees with the note is "
         "refused"),
        (audio_problem({}, {"available": False}) is not None,
         "a missing audio row on an unavailable host is refused"),
        (audio_problem({}, None) is None,
         "a core without an audio block hides all audio rows and passes"),
        (audio_problem({AUDIO_LABEL: {"value": AUDIO_OFF, "title": AUDIO_OFF}},
                       None) is not None,
         "an audio row on a core without an audio block is refused"),
        (capture_path_problem(capture_xcb_metrics, capture_xcb) is None,
         "the capture path row names the damage watch and its read counts"),
        (capture_path_problem(
            {CAPTURE_PATH_LABEL: {
                "value": "定时采样",
                "title": capture_xcb_metrics[CAPTURE_PATH_LABEL]["title"],
            }}, capture_xcb) is not None,
         "a capture path naming another change source is refused"),
        (capture_path_problem(
            {CAPTURE_PATH_LABEL: {
                "value": "damage 订阅", "title": "damage watch",
            }}, capture_xcb) is not None,
         "a capture path without the read-count hover text is refused"),
        (capture_path_problem({}, capture_xcb) is not None,
         "a missing capture path row on a reporting host is refused"),
        (capture_path_problem(capture_xcb_metrics, {}) is not None,
         "a capture path row on a core without a change source is refused"),
        (capture_path_problem({}, {}) is None,
         "a synthetic source hides the capture path row and passes"),
        (capture_path_problem(capture_dxgi_metrics, capture_dxgi) is None,
         "a dxgi source names its dirty rectangles without the x11 hint"),
        (capture_path_problem(capture_spread_metrics, capture_spread) is None,
         "several x11 damage rectangles add the union sentence to the hover"),
        (capture_path_problem(
            {CAPTURE_PATH_LABEL: {
                "value": "定时采样",
                "title": CAPTURE_PATH_HINT.format(
                    full=2, rect=0, scan=12, total=135),
            }}, capture_spread) is not None,
         "a spread of damage rectangles without the union sentence is refused"),
        (capture_path_problem(
            {CAPTURE_PATH_LABEL: {
                "value": "定时采样",
                "title": CAPTURE_PATH_HINT.format(
                    full=2, rect=0, scan=12, total=135)
                + CAPTURE_PATH_SPREAD.format(rects=3, area=480000),
            }}, {**capture_spread, "damage_rects": 1}) is not None,
         "a union sentence on a single-rectangle change is refused"),
        (encode_p95_problem(encode_good, encode_pipeline) is None,
         "the encode P95 row matches the host's measured window"),
        (encode_p95_problem(
            {ENCODE_P95_LABEL: {"value": "9.9 ms"}}, encode_pipeline) is not None,
         "an encode P95 disagreeing with /api/stats is refused"),
        (encode_p95_problem({}, encode_pipeline) is not None,
         "a missing encode P95 row on a measured host is refused"),
        (encode_p95_problem(encode_good, {"measured": False}) is not None,
         "an encode P95 row before the first measured window is refused"),
        (encode_p95_problem({}, {"measured": False}) is None,
         "a host without a measured window hides encode P95 and passes"),
        (encode_p95_problem(
            {ENCODE_P95_LABEL: {"value": "1.0 ms"}}, encode_pipeline,
            ["1.0 ms"]) is None,
         "an encode P95 from one poll earlier passes when the host reported it"),
        (encode_p95_problem(
            {ENCODE_P95_LABEL: {"value": "soon"}}, encode_pipeline) is not None,
         "an encode P95 that is not a millisecond reading is refused"),
        (send_latency_problem(send_good, send_pipeline) is None,
         "the send latency row matches the host's capture-to-send reading"),
        (send_latency_problem(
            {SEND_LATENCY_LABEL: {
                "value": "9.9 ms", "title": SEND_LATENCY_HINT,
            }}, send_pipeline) is not None,
         "a send latency disagreeing with /api/stats is refused"),
        (send_latency_problem({}, send_pipeline) is not None,
         "a missing send latency row on a measured host is refused"),
        (send_latency_problem(send_good, {**send_pipeline, "measured": False})
         is not None,
         "a send latency row before the first measured window is refused"),
        (send_latency_problem({}, {**send_pipeline, "measured": False}) is None,
         "a host without a measured window hides send latency and passes"),
        (send_latency_problem(send_good, {**send_pipeline, "age_p95_us": 0})
         is not None,
         "a send latency row on a window that sent nothing is refused"),
        (send_latency_problem({}, {**send_pipeline, "age_p95_us": 0}) is None,
         "a window that sent nothing hides send latency and passes"),
        (send_latency_problem(
            {SEND_LATENCY_LABEL: {
                "value": "3.0 ms", "title": SEND_LATENCY_HINT,
            }}, send_pipeline, ["3.0 ms"]) is None,
         "a send latency from one poll earlier passes when the host "
         "reported it"),
        (send_latency_problem(
            {SEND_LATENCY_LABEL: {"value": "3.4 ms", "title": "3.4 ms"}},
            send_pipeline) is not None,
         "a send latency hover text missing the explanation is refused"),
        (send_latency_problem(
            {SEND_LATENCY_LABEL: {"value": "soon", "title": SEND_LATENCY_HINT}},
            send_pipeline) is not None,
         "a send latency that is not a millisecond reading is refused"),
        (keyframes_problem(keyframes_good, keyframes_capture) is None,
         "the keyframes row matches the host's lifetime counter pair"),
        (keyframes_problem(
            {KEYFRAMES_LABEL: {
                "value": "9/58",
                "title": KEYFRAMES_HINT.format(frames=58, keyframes=3),
            }}, keyframes_capture) is not None,
         "a keyframes count disagreeing with /api/stats is refused"),
        (keyframes_problem(
            {KEYFRAMES_LABEL: {
                "value": "3/58",
                "title": KEYFRAMES_HINT.format(frames=58, keyframes=9),
            }}, keyframes_capture) is not None,
         "a keyframes hover stating a different count is refused"),
        (keyframes_problem(
            {KEYFRAMES_LABEL: {"value": "3/58", "title": "3/58"}},
            keyframes_capture) is not None,
         "a keyframes hover missing the explanation is refused"),
        (keyframes_problem(
            {KEYFRAMES_LABEL: {
                "value": "3", "title": KEYFRAMES_HINT.format(frames=58, keyframes=3),
            }}, keyframes_capture) is not None,
         "a keyframes value that is not a pair is refused"),
        (keyframes_problem({}, keyframes_capture) is not None,
         "a missing keyframes row on a host with frames is refused"),
        (keyframes_problem(keyframes_good, {"frames": 0, "keyframes": 0})
         is not None,
         "a keyframes row on a host with no frames yet is refused"),
        (keyframes_problem({}, {"frames": 0, "keyframes": 0}) is None,
         "a host with no frames yet hides keyframes and passes"),
        (keyframes_problem(
            keyframes_good, {"frames": 58, "keyframes": None}) is not None,
         "a keyframes row on a core that does not report the counters is "
         "refused"),
        (keyframes_problem({}, {"frames": 58}) is None,
         "a core without keyframe counters hides the row and passes"),
        (keyframes_problem(
            keyframes_good, keyframes_stale_capture,
            ["3/58"], [KEYFRAMES_HINT.format(frames=58, keyframes=3)]) is None,
         "a keyframes pair from one poll earlier passes when the host "
         "reported it"),
        (grab_p95_problem(grab_good, grab_pipeline) is None,
         "the grab P95 row carries the read count, slowest read and skips"),
        (grab_p95_problem(
            {GRAB_P95_LABEL: {
                "value": "2.5 ms",
                "title": GRAB_HINT.format(value=40, max="7.4", skipped=3),
            }},
            {**grab_pipeline, "grab_max_us": 9900}) is not None,
         "a grab P95 hover text disagreeing with the slowest read is refused"),
        (grab_p95_problem(
            {GRAB_P95_LABEL: {
                "value": "9.9 ms",
                "title": GRAB_HINT.format(value=40, max="7.4", skipped=3),
            }}, grab_pipeline) is not None,
         "a grab P95 disagreeing with /api/stats is refused"),
        (grab_p95_problem({}, grab_pipeline) is not None,
         "a missing grab P95 row on a host that read the screen is refused"),
        (grab_p95_problem(grab_good, {**grab_pipeline, "grabs": 0}) is not None,
         "a grab P95 row on a host with no timed reads is refused"),
        (grab_p95_problem({}, {**grab_pipeline, "grabs": 0}) is None,
         "a host with no timed reads hides grab P95 and passes"),
        (grab_p95_problem({}, {**grab_pipeline, "measured": False}) is None,
         "a host without a measured window hides grab P95 and passes"),
        (queue_problem(queue_good, queue_pipeline) is None,
         "the queue depth row matches the host's window"),
        (queue_problem({QUEUE_LABEL: {"value": "9", "title": "9"}},
                       queue_pipeline) is not None,
         "a queue depth disagreeing with /api/stats is refused"),
        (queue_problem({QUEUE_LABEL: {"value": "1", "title": "1"}},
                       queue_pipeline, ["1"]) is None,
         "a queue depth from one poll earlier passes when the host reported "
         "it"),
        (queue_problem({}, queue_pipeline) is not None,
         "a missing queue depth row on a reporting host is refused"),
        (queue_problem({QUEUE_LABEL: {"value": "0", "title": "0"}},
                       {"measured": False}) is not None,
         "a queue depth row on a core without queue_depth is refused"),
        (queue_problem({}, {"measured": False}) is None,
         "a core without queue_depth hides the row and passes"),
        (queue_problem({QUEUE_LABEL: {"value": "soon"}}, queue_pipeline)
         is not None,
         "a queue depth that is not a whole number is refused"),
        (memory_peak_problem(memory_good, memory_totals) is None,
         "the memory hover text names the peak since start"),
        (memory_peak_problem(
            {MEMORY_LABEL: {
                "value": "46 MiB",
                "title": MEMORY_HINT_PREFIX + "120 MiB",
            }}, memory_totals) is not None,
         "a memory peak ahead of /api/stats is refused"),
        (memory_peak_problem(
            {MEMORY_LABEL: {
                "value": "46 MiB",
                "title": MEMORY_HINT_PREFIX + "20 MiB",
            }}, memory_totals) is not None,
         "a memory peak behind /api/stats is refused"),
        (memory_peak_problem(
            {MEMORY_LABEL: {"value": "46 MiB", "title": "46 MiB"}},
            memory_totals) is not None,
         "a memory row without the peak hover text is refused"),
        (memory_peak_problem(
            {MEMORY_LABEL: {"value": "46 MiB", "title": "46 MiB"}},
            {"rss_bytes": 46 * 1024 * 1024, "rss_peak_bytes": 0}) is None,
         "a core that reports no peak keeps the plain value hover and passes"),
        (memory_peak_problem(
            {MEMORY_LABEL: {
                "value": "46 MiB",
                "title": MEMORY_HINT_PREFIX + "48 MiB",
            }}, {"rss_bytes": 46 * 1024 * 1024, "rss_peak_bytes": 0})
         is not None,
         "a peak hover text on a host reporting no peak is refused"),
        (memory_peak_problem(
            {MEMORY_LABEL: {
                "value": "46 MiB",
                "title": MEMORY_HINT_PREFIX + "48",
            }}, memory_totals) is not None,
         "a memory peak without a unit is refused"),
        (memory_peak_problem({}, memory_totals) is not None,
         "a missing host memory row is refused"),
        (uptime_problem(uptime_good, uptime_totals) is None,
         "the uptime row prints the host's span in the shared words"),
        (uptime_problem(
            {UPTIME_LABEL: {"value": "9m 12s", "title": "9m 12s"}},
            uptime_totals) is not None,
         "an uptime ahead of /api/stats is refused"),
        (uptime_problem(
            {UPTIME_LABEL: {"value": "1m 2s", "title": "1m 2s"}},
            uptime_totals) is not None,
         "an uptime behind /api/stats is refused"),
        (uptime_problem(
            {UPTIME_LABEL: {"value": "soon", "title": "soon"}},
            uptime_totals) is not None,
         "an uptime that is not a span is refused"),
        (uptime_problem({}, uptime_totals) is not None,
         "a missing uptime row on a reporting host is refused"),
        (uptime_problem({UPTIME_LABEL: {"value": "3m 12s"}}, {}) is not None,
         "an uptime row on a core without uptime_ms is refused"),
        (uptime_problem({}, {}) is None,
         "a core without uptime_ms hides the row and passes"),
        (uptime_problem(
            {UPTIME_LABEL: {"value": "2h 1m"}},
            {"uptime_ms": (2 * 3600 + 60 + 40) * 1000}) is None,
         "an hour-wide reading truncated to minutes passes"),
        (capture_backend_problem(capture_backend_good, capture_backend_stats)
         is None,
         "the capture backend row names the grabber and its hover text"),
        (capture_backend_problem(
            capture_backend_stopped,
            {**capture_backend_stats, "running": False}) is None,
         "a stopped capture loop is marked on the backend row"),
        (capture_backend_problem(
            capture_backend_good,
            {**capture_backend_stats, "running": False}) is not None,
         "a stopped capture loop without the marker is refused"),
        (capture_backend_problem(
            capture_backend_stopped, capture_backend_stats) is not None,
         "a stop marker on a running capture loop is refused"),
        (capture_backend_problem(
            {BACKEND_LABEL: {"value": "x11-shm", "title": "x11-shm"}},
            capture_backend_stats) is not None,
         "a backend row without the backend hover text is refused"),
        (capture_backend_problem(
            capture_backend_fallback,
            {"backend": "synthetic", "available": False, "running": True,
             "note": "capture disabled by configuration"}) is None,
         "a synthetic fallback names the host's reason on hover"),
        (capture_backend_problem(
            capture_backend_good, {"backend": "x11-shm", "running": True})
         is not None,
         "a real grabber's hover text without available=true is refused"),
        (capture_backend_problem({}, capture_backend_stats) is not None,
         "a missing capture backend row is refused"),
        (capture_backend_problem(
            {BACKEND_LABEL: {"value": "x11-shm", "title": "x11-shm"}},
            {"backend": "x11-shm", "running": True}) is None,
         "an older core without available keeps the plain value hover"),
        (input_backend_problem(input_backend_good, input_backend_stats) is None,
         "the input backend row names the injector"),
        (input_backend_problem(
            input_backend_unavailable, input_backend_note) is None,
         "an unavailable injector is marked with the host's reason on hover"),
        (input_backend_problem(
            {INPUT_BACKEND_LABEL: {"value": "none", "title": "none"}},
            input_backend_note) is not None,
         "an unavailable injector without the marker is refused"),
        (input_backend_problem(
            {INPUT_BACKEND_LABEL: {
                "value": "x11-xtest" + INPUT_UNAVAILABLE_SUFFIX,
                "title": "x11-xtest",
            }}, input_backend_stats) is not None,
         "an unavailable marker on an available injector is refused"),
        (input_backend_problem(
            {INPUT_BACKEND_LABEL: {
                "value": "none" + INPUT_UNAVAILABLE_SUFFIX,
                "title": "none" + INPUT_UNAVAILABLE_SUFFIX,
            }}, input_backend_note) is not None,
         "an unavailable injector without the host reason on hover is refused"),
        (input_backend_problem({}, input_backend_stats) is not None,
         "a missing input backend row on a reporting host is refused"),
        (input_backend_problem(
            {INPUT_BACKEND_LABEL: {"value": "x11-xtest", "title": "x11-xtest"}},
            {}) is not None,
         "an input backend row on a core without the block is refused"),
        (input_backend_problem({}, {}) is None,
         "a core without the input block hides the row and passes"),
        (input_backend_problem(
            {INPUT_BACKEND_LABEL: {
                "value": "none" + INPUT_UNAVAILABLE_SUFFIX,
                "title": "none" + INPUT_UNAVAILABLE_SUFFIX,
            }}, {"backend": "none", "available": False}) is None,
         "an unavailable injector without a note keeps the plain value hover"),
        (live_state_problem(
            {"present": True, "state": "live", "text": "采集中"},
            {"measured": True}) is None,
         "a measured capture window shows 采集中 in the header chip"),
        (live_state_problem(
            {"present": True, "state": "idle", "text": "空闲"},
            {"measured": False}) is None,
         "an unmeasured capture window shows 空闲 in the header chip"),
        (live_state_problem(
            {"present": True, "state": "idle", "text": "空闲"},
            {"measured": True}) is not None,
         "空闲 on a measured window is refused"),
        (live_state_problem(
            {"present": True, "state": "live", "text": "采集中"},
            {}) is not None,
         "采集中 on a core that does not report measured is refused"),
        (live_state_problem(
            {"present": False, "state": "", "text": ""},
            {"measured": True}) is not None,
         "a missing header chip on a reporting host is refused"),
        (live_state_problem(
            {"present": True, "state": "live", "text": "实时"},
            {"measured": True}) is not None,
         "a header chip with another word than the full card is refused"),
    ]
    failed = 0
    for ok, title in checks:
        print(("ok: " if ok else "FAIL: ") + title)
        if not ok:
            failed += 1
    print(f"{len(checks) - failed}/{len(checks)} checks passed")
    return 0 if failed == 0 else 1


def get_json(port: int, path: str, token: str) -> dict:
    request = urllib.request.Request(f"http://127.0.0.1:{port}{path}")
    request.add_header("Authorization", f"Bearer {token}")
    with urllib.request.urlopen(request, timeout=5.0) as reply:
        return json.loads(reply.read())


async def run(args: argparse.Namespace) -> int:
    workdir = Path(tempfile.mkdtemp(prefix="molink-kick-page-"))
    print(f"workdir: {workdir}", flush=True)
    core = Core(
        args.core,
        str(Path(args.web_root).resolve()),
        workdir,
        CODE,
        extra_args=(
            ["--no-input", "--no-clipboard"]
            if args.capture
            else ["--no-capture", "--no-input", "--no-clipboard"]
        ),
        # Pin the low-delay stream so the viewer's media traffic line has real
        # video frames to count on the synthetic source (auto mode only
        # offers tiles until the movement heuristic switches).
        extra_settings={"video_mode": "stream", "stream_codec": "vp9"},
    )
    result: dict = {"steps": [], "failures": []}

    def ok(message: str) -> None:
        result["steps"].append(message)
        print(f"ok: {message}", flush=True)

    def fail(message: str) -> None:
        result["failures"].append(message)
        print(f"FAIL: {message}", file=sys.stderr, flush=True)

    chrome_proc = None
    try:
        core.start(require_input=False)
        token = core.ready.get("token", "")
        if not token:
            sys.exit("the ready line carried no session token")
        origin = core.ui_url
        print(f"viewer url: {origin}", flush=True)

        chrome = find_chrome(args.chrome)
        profile = workdir / "chrome-profile"
        env = dict(os.environ)
        env["DISPLAY"] = env.get("DISPLAY", ":99")
        chrome_proc = subprocess.Popen(
            [
                chrome,
                "--headless=new",
                "--disable-gpu",
                "--no-sandbox",
                "--disable-dev-shm-usage",
                f"--window-size={args.width},{args.height}",
                "--remote-debugging-port=0",
                f"--user-data-dir={profile}",
                "--lang=zh-CN",
                "about:blank",
            ],
            stdout=subprocess.DEVNULL,
            stderr=subprocess.DEVNULL,
            env=env,
        )
        port_file = profile / "DevToolsActivePort"

        def devtools_port():
            if not port_file.exists():
                return None
            try:
                return int(port_file.read_text().splitlines()[0])
            except (ValueError, IndexError):
                return None

        devtools = await wait_for(devtools_port, "Chrome DevTools port")

        def page_target():
            try:
                with urllib.request.urlopen(
                    f"http://127.0.0.1:{devtools}/json/list", timeout=3
                ) as response:
                    targets = json.load(response)
            except Exception:
                return None
            for target in targets:
                if target.get("type") == "page" and target.get(
                    "webSocketDebuggerUrl"
                ):
                    return target
            return None

        target = await wait_for(page_target, "page target")
        cdp = Cdp(target["webSocketDebuggerUrl"])
        await cdp.open()
        await cdp.send("Runtime.enable")
        await cdp.send("Page.enable")
        await cdp.send("Page.navigate", {"url": origin})
        await wait_for(
            lambda: cdp.eval("document.readyState === 'complete'"),
            "first page load", timeout=45,
        )
        await cdp.eval(
            "(() => { try { localStorage.setItem('molink.lang', 'zh-CN'); }"
            " catch (error) { return false; } return true; })()"
        )
        await cdp.send("Page.reload", {})
        await wait_for(
            lambda: cdp.eval(HOME_READY_JS), "the local home page", timeout=45,
        )

        async def page_rows() -> list[dict]:
            return session_rows(await cdp.eval(ROWS_JS))

        initial = await page_rows()
        if initial:
            fail(f"a fresh host already lists sessions: {initial}")
        else:
            ok("a fresh host shows no session row in the live status card")
        async def empty_ready():
            view = await cdp.eval(EMPTY_JS)
            return view if view.get("present") else None

        try:
            empty = await wait_for(empty_ready, "the empty-session line")
        except Exception:  # noqa: BLE001 - report what the page shows
            empty = await cdp.eval(EMPTY_JS)
        problem = empty_problem(empty)
        if problem:
            fail(problem)
        else:
            ok(f"a fresh host prints '{NO_SESSIONS_TEXT}' in place of session "
               "rows")

        url = f"ws://127.0.0.1:{core.port}/ws/session?token={CODE}"
        ws = await websockets.connect(url, max_size=None, open_timeout=10)
        try:
            await ws.send(json.dumps(HELLO))
            welcome = None
            deadline = time.time() + 10
            while time.time() < deadline and welcome is None:
                message = await asyncio.wait_for(ws.recv(), timeout=5)
                if isinstance(message, (bytes, bytearray)):
                    continue
                data = json.loads(message)
                if data.get("type") == "welcome":
                    welcome = data
            if welcome is None:
                raise RuntimeError("the viewer never received a welcome")
            ok("a protocol viewer is authenticated against the host")
            # Ask for the foreground push lease so the host actually puts
            # frames on the wire for this viewer; the card's video line has
            # nothing real to count otherwise.
            await ws.send(json.dumps({"type": "video-push", "on": True}))

            authed: list[dict] = []

            def host_sessions() -> list[dict]:
                nonlocal authed
                stats = get_json(core.port, "/api/stats", token)
                authed = [
                    session
                    for session in stats.get("sessions") or []
                    if session.get("authenticated")
                ]
                return authed

            await wait_for(
                lambda: len(host_sessions()) == 1,
                "one authenticated session on /api/stats", timeout=10,
            )
            session_id = int(authed[0]["id"])
            print(f"probe: viewer session id={session_id}", flush=True)

            async def row_ready():
                rows = await page_rows()
                return None if kick_row_problem(rows, session_id) else rows

            try:
                rows = await wait_for(
                    row_ready,
                    f"the page row for session {session_id}", timeout=10,
                )
            except Exception:  # noqa: BLE001 - report what the page shows
                rows = await page_rows()
                fail(kick_row_problem(rows, session_id)
                     or f"the page row for session {session_id} never showed")
            else:
                ok(f"the live status card lists session #{session_id} with a "
                   "disconnect button (断开此会话)")
                gone = await cdp.eval(EMPTY_JS)
                problem = empty_problem(gone)
                if problem:
                    fail(problem)
                else:
                    ok(f"the '{NO_SESSIONS_TEXT}' line gives way once session "
                       f"#{session_id} is listed")

            # The row also names the carrier that moves this viewer's control
            # and file bytes, in the same words /api/stats reports, with the
            # host's own fallback reason in its hover text. Without this the
            # panel could not say why a viewer is not on QUIC.
            transport = authed[0].get("transport") or {}

            async def carrier_ready():
                rows = await page_rows()
                mine = [row for row in rows if row["id"] == session_id]
                if not mine or carrier_problem(mine[0], transport) is not None:
                    return None
                return mine

            try:
                await wait_for(carrier_ready, "the session carrier badge",
                               timeout=10)
            except Exception:  # noqa: BLE001 - report what the page shows
                rows = await page_rows()
                mine = [row for row in rows if row["id"] == session_id]
                fail(
                    (carrier_problem(mine[0], transport) if mine else None)
                    or f"session #{session_id} has no carrier badge "
                    f"(row {mine[0] if mine else None!r})"
                )
            else:
                ok(f"the session row names its carrier {transport.get('label')!r} "
                   "with the host's own reason in the hover text")

            # The row lists the channels this connection carries in the
            # host's own order and words, and names the ones hello asked for
            # that the host withheld (here: clipboard, because the probe host
            # runs with --no-clipboard). Same numbers as /api/stats.
            async def channels_ready():
                rows = await page_rows()
                mine = [row for row in rows if row["id"] == session_id]
                if not mine or channel_problem(mine[0], authed[0]) is not None:
                    return None
                return mine

            try:
                await wait_for(channels_ready, "the session channel list",
                               timeout=10)
            except Exception:  # noqa: BLE001 - report what the page shows
                rows = await page_rows()
                mine = [row for row in rows if row["id"] == session_id]
                fail(
                    (channel_problem(mine[0], authed[0]) if mine else None)
                    or f"session #{session_id} has no channel list "
                    f"(row {mine[0] if mine else None!r})"
                )
            else:
                ok(f"the session row lists its channels "
                   f"{(authed[0].get('channels') or {})} and refused "
                   f"{(authed[0].get('channels_refused') or [])} with the "
                   "host's own gate hint")

            # The row also names the rung the host is encoding for this viewer
            # and the rate it receives now, in the same words the full stats
            # card uses. The codec is stable and must match /api/stats; the
            # rate comes from the host's last closed window while the card
            # polls every two seconds, so a page reading may lag one window.
            async def stream_ready():
                host_sessions()
                rows = await page_rows()
                mine = [row for row in rows if row["id"] == session_id]
                if not mine or not authed:
                    return None
                if authed[0].get("stream_kbps") is None:
                    return None
                rung = mine[0].get("stream")
                if not rung or rung[1] is None or rung[1] <= 0:
                    return None
                if live_stream_problem(mine[0], authed[0]) is not None:
                    return None
                return mine

            try:
                rows = await wait_for(
                    stream_ready, "the session stream rung line", timeout=25,
                )
            except Exception:  # noqa: BLE001 - report what the page shows
                host_sessions()
                rows = await page_rows()
                mine = [row for row in rows if row["id"] == session_id]
                fail(
                    (live_stream_problem(mine[0], authed[0])
                     if mine and authed else None)
                    or f"session #{session_id} has no stream rung line "
                    f"(row {mine[0] if mine else None!r}, /api/stats "
                    f"{authed[0].get('stream_codec') if authed else None!r} / "
                    f"{authed[0].get('stream_kbps') if authed else None} kbps)"
                )
            else:
                row = [r for r in rows if r["id"] == session_id][0]
                session = authed[0]
                ok(f"the session row names the stream rung "
                   f"({row['stream_text']}, /api/stats "
                   f"{session.get('stream_codec')} / "
                   f"{session.get('stream_kbps')} kbps)")

            # The live status card also restores the capture liveness rows:
            # the age of the newest published frame (with the read age and
            # skipped slots in its hover text) and the host's own verdict
            # derived from it. Same words and thresholds as the full card.
            async def liveness_ready():
                metrics = await cdp.eval(METRICS_JS)
                pipeline = get_json(
                    core.port, "/api/stats", token
                ).get("pipeline") or {}
                if frame_age_problem(metrics, pipeline) is not None:
                    return None
                if liveness_problem(metrics, pipeline) is not None:
                    return None
                return metrics, pipeline

            try:
                metrics, pipeline = await wait_for(
                    liveness_ready, "the capture liveness rows", timeout=15,
                )
            except Exception:  # noqa: BLE001 - report what the page shows
                metrics = await cdp.eval(METRICS_JS)
                pipeline = get_json(
                    core.port, "/api/stats", token
                ).get("pipeline") or {}
                fail(
                    frame_age_problem(metrics, pipeline)
                    or liveness_problem(metrics, pipeline)
                    or "the live status card has no capture liveness rows"
                )
            else:
                age = metrics.get(FRAME_AGE_LABEL) or {}
                state = metrics.get(LIVENESS_LABEL) or {}
                ok(f"the live status card shows frame age "
                   f"({age.get('value')}) and capture state "
                   f"({state.get('value')}, /api/stats state "
                   f"{pipeline.get('state')!r}, since_frame_ms "
                   f"{pipeline.get('since_frame_ms')} ms)")

            # The card header also carries the full card's live/idle chip:
            # 采集中 once the host measured a capture window, 空闲 before
            # that, with the same word for the same /api/stats.pipeline flag.
            async def live_state_ready():
                view = await cdp.eval(LIVE_JS)
                pipeline = get_json(
                    core.port, "/api/stats", token
                ).get("pipeline") or {}
                if live_state_problem(view, pipeline) is not None:
                    return None
                return view, pipeline

            try:
                live_view, live_pipeline = await wait_for(
                    live_state_ready, "the header live-state chip", timeout=15,
                )
            except Exception:  # noqa: BLE001 - report what the page shows
                live_view = await cdp.eval(LIVE_JS)
                live_pipeline = get_json(
                    core.port, "/api/stats", token
                ).get("pipeline") or {}
                fail(
                    live_state_problem(live_view, live_pipeline)
                    or "the live status card header has no live-state chip"
                )
            else:
                ok(f"the card header shows the live-state chip "
                   f"({live_view.get('text')}, /api/stats measured "
                   f"{bool(live_pipeline.get('measured'))})")

            # The live status card also names the loopback hub: format and
            # listener count when audio is up (with its bitrate and profile),
            # or the host's own reason when it is down, matching /api/stats.
            async def audio_ready():
                metrics = await cdp.eval(METRICS_JS)
                audio = get_json(core.port, "/api/stats", token).get("audio")
                if audio_problem(metrics, audio) is not None:
                    return None
                return metrics, audio

            try:
                metrics, audio_stats = await wait_for(
                    audio_ready, "the loopback audio rows", timeout=15,
                )
            except Exception:  # noqa: BLE001 - report what the page shows
                metrics = await cdp.eval(METRICS_JS)
                audio_stats = get_json(
                    core.port, "/api/stats", token
                ).get("audio")
                fail(
                    audio_problem(metrics, audio_stats)
                    or "the live status card has no loopback audio rows"
                )
            else:
                row = metrics.get(AUDIO_LABEL) or {}
                if audio_stats.get("available") is True:
                    ok(f"the live status card names loopback audio "
                       f"({row.get('value')}, /api/stats available: true, "
                       f"backend {audio_stats.get('backend')!r}, quality "
                       f"{audio_stats.get('quality')!r})")
                else:
                    ok(f"the live status card reports loopback audio off "
                       f"({row.get('value')}, /api/stats available: false, "
                       f"note {audio_stats.get('note')!r})")

            # The live status card also names how the host notices screen
            # changes and how long capture/encode take. The synthetic probe
            # host has no change source and times no screen reads, so those
            # two rows must stay hidden; the encode P95 row must match a
            # reading the host reported while the page polled.
            seen_encode: list[str] = []
            seen_grab: list[str] = []
            seen_grab_titles: list[str] = []
            seen_queue: list[str] = []
            seen_age: list[str] = []
            seen_keyframes: list[str] = []
            seen_keyframe_titles: list[str] = []

            async def diagnostics_ready():
                metrics = await cdp.eval(METRICS_JS)
                stats = get_json(core.port, "/api/stats", token)
                pipeline = stats.get("pipeline") or {}
                capture = stats.get("capture") or {}
                input_stats = stats.get("input") or {}
                totals = stats.get("totals") or {}
                if pipeline.get("queue_depth") is not None:
                    seen_queue.append(str(pipeline.get("queue_depth")))
                    if len(seen_queue) > 40:
                        del seen_queue[0]
                if pipeline.get("measured"):
                    seen_encode.append(p95_ms(pipeline.get("encode_p95_us")))
                    if len(seen_encode) > 40:
                        del seen_encode[0]
                    if int(pipeline.get("age_p95_us") or 0) > 0:
                        seen_age.append(p95_ms(pipeline.get("age_p95_us")))
                        if len(seen_age) > 40:
                            del seen_age[0]
                    if int(pipeline.get("grabs") or 0) > 0:
                        seen_grab.append(p95_ms(pipeline.get("grab_p95_us")))
                        seen_grab_titles.append(GRAB_HINT.format(
                            value=int(pipeline.get("grabs") or 0),
                            max=f"{float(pipeline.get('grab_max_us') or 0) / 1000:.1f}",
                            skipped=int(pipeline.get("grab_skips") or 0),
                        ))
                        if len(seen_grab) > 40:
                            del seen_grab[0]
                            del seen_grab_titles[0]
                frames = int(capture.get("frames") or 0)
                raw_keyframes = capture.get("keyframes")
                if frames > 0 and raw_keyframes is not None:
                    seen_keyframes.append(f"{int(raw_keyframes)}/{frames}")
                    seen_keyframe_titles.append(KEYFRAMES_HINT.format(
                        frames=frames, keyframes=int(raw_keyframes)))
                    if len(seen_keyframes) > 40:
                        del seen_keyframes[0]
                        del seen_keyframe_titles[0]
                problem = (
                    capture_backend_problem(metrics, capture)
                    or input_backend_problem(metrics, input_stats)
                    or capture_path_problem(metrics, capture)
                    or encode_p95_problem(metrics, pipeline, seen_encode)
                    or send_latency_problem(metrics, pipeline, seen_age)
                    or grab_p95_problem(
                        metrics, pipeline, seen_grab, seen_grab_titles
                    )
                    or keyframes_problem(
                        metrics, capture, seen_keyframes,
                        seen_keyframe_titles,
                    )
                    or queue_problem(metrics, pipeline, seen_queue)
                    or memory_peak_problem(metrics, totals)
                    or uptime_problem(metrics, totals)
                )
                if problem is not None:
                    return None
                return metrics, pipeline, capture, input_stats, totals

            try:
                metrics, pipeline, capture, input_stats, totals = await wait_for(
                    diagnostics_ready, "the capture diagnostic rows", timeout=15,
                )
            except Exception:  # noqa: BLE001 - report what the page shows
                metrics = await cdp.eval(METRICS_JS)
                stats = get_json(core.port, "/api/stats", token)
                pipeline = stats.get("pipeline") or {}
                capture = stats.get("capture") or {}
                input_stats = stats.get("input") or {}
                totals = stats.get("totals") or {}
                fail(
                    capture_backend_problem(metrics, capture)
                    or input_backend_problem(metrics, input_stats)
                    or capture_path_problem(metrics, capture)
                    or encode_p95_problem(metrics, pipeline, seen_encode)
                    or send_latency_problem(metrics, pipeline, seen_age)
                    or grab_p95_problem(
                        metrics, pipeline, seen_grab, seen_grab_titles
                    )
                    or keyframes_problem(
                        metrics, capture, seen_keyframes,
                        seen_keyframe_titles,
                    )
                    or queue_problem(metrics, pipeline, seen_queue)
                    or memory_peak_problem(metrics, totals)
                    or uptime_problem(metrics, totals)
                    or "the live status card has no capture diagnostic rows"
                )
            else:
                row = metrics.get(ENCODE_P95_LABEL) or {}
                age_row = metrics.get(SEND_LATENCY_LABEL) or {}
                backend_row = metrics.get(BACKEND_LABEL) or {}
                input_row = metrics.get(INPUT_BACKEND_LABEL) or {}
                path_row = metrics.get(CAPTURE_PATH_LABEL) or {}
                grab_row = metrics.get(GRAB_P95_LABEL) or {}
                queue_row = metrics.get(QUEUE_LABEL) or {}
                memory_row = metrics.get(MEMORY_LABEL) or {}
                uptime_row = metrics.get(UPTIME_LABEL) or {}
                keyframes_row = metrics.get(KEYFRAMES_LABEL) or {}
                ok(f"the live status card names the capture backend "
                   f"({backend_row.get('value')}, hover "
                   f"{backend_row.get('title')!r}, /api/stats backend "
                   f"{capture.get('backend')!r} running "
                   f"{capture.get('running')!r})")
                ok(f"the live status card names the input backend "
                   f"({input_row.get('value')}, hover "
                   f"{input_row.get('title')!r}, /api/stats backend "
                   f"{input_stats.get('backend')!r} available "
                   f"{input_stats.get('available')!r})")
                ok(f"the live status card shows capture diagnostics "
                   f"(encode P95 {row.get('value')}, send latency P95 "
                   f"{age_row.get('value') or 'hidden'}, damage "
                   f"{capture.get('damage')!r} -> "
                   f"{path_row.get('value')!r}, grabs "
                   f"{pipeline.get('grabs')} -> {grab_row.get('value')!r})")
                ok(f"the live status card shows queue depth and memory peak "
                   f"(queue {queue_row.get('value')}, memory "
                   f"{memory_row.get('value')} hover "
                   f"{memory_row.get('title')!r}, /api/stats peak "
                   f"{totals.get('rss_peak_bytes')})")
                ok(f"the live status card shows the host uptime "
                   f"({uptime_row.get('value')}, /api/stats uptime_ms "
                   f"{totals.get('uptime_ms')})")
                ok(f"the live status card counts the capture keyframes "
                   f"({keyframes_row.get('value')}, /api/stats "
                   f"{capture.get('keyframes')}/{capture.get('frames')})")

            # What the media channels put on the wire for this viewer: the
            # synthetic host sends real frames, so the video line must count
            # them (possibly an earlier poll) in the same units the full card
            # uses, while the audio line stays hidden because hello never
            # asked for that channel.
            async def media_ready():
                host_sessions()
                rows = await page_rows()
                mine = [row for row in rows if row["id"] == session_id]
                if not mine or not authed:
                    return None
                if live_media_problem(mine[0], authed[0]) is not None:
                    return None
                return mine

            try:
                rows = await wait_for(
                    media_ready, "the session media traffic", timeout=15,
                )
            except Exception:  # noqa: BLE001 - report what the page shows
                host_sessions()
                rows = await page_rows()
                mine = [row for row in rows if row["id"] == session_id]
                fail(
                    (live_media_problem(mine[0], authed[0])
                     if mine and authed else None)
                    or f"session #{session_id} has no media traffic line "
                    f"(row {mine[0] if mine else None!r})"
                )
            else:
                session = authed[0]
                row = [r for r in rows if r["id"] == session_id][0]
                ok(f"the session row counts the video this viewer received "
                   f"({row['video'][0]} frames / {row['video'][1]} B on the "
                   f"page, {session.get('stream_frames')} / "
                   f"{session.get('stream_bytes')} on /api/stats) and hides "
                   "audio, which hello did not ask for")

            # The row also prints the viewer's own round-trip once the viewer
            # reports a health sample; before any sample it must carry the
            # full card's `暂无客户端上报` placeholder instead of a made-up
            # 0 ms or an empty slot.
            rows = await page_rows()
            mine = [row for row in rows if row["id"] == session_id]
            if not mine or mine[0]["rtt"] is not None:
                fail(
                    f"session #{session_id} shows an RTT before the viewer "
                    f"reported one (row {mine[0] if mine else None!r})"
                )
            elif (not mine[0]["no_viewer"]
                  or mine[0]["no_viewer_text"] != NO_VIEWER_TEXT):
                fail(
                    f"session #{session_id} does not show "
                    f"'{NO_VIEWER_TEXT}' before the viewer reports a sample "
                    f"(row {mine[0] if mine else None!r})"
                )
            else:
                ok(f"the session row shows '{NO_VIEWER_TEXT}' before the "
                   "viewer reports a sample")

            await ws.send(json.dumps({
                "type": "viewer", "fps": 30, "dropped": 0, "rx": 12000,
                "rtt": 42,
            }))

            async def rtt_ready():
                host_sessions()
                rows = await page_rows()
                mine = [row for row in rows if row["id"] == session_id]
                if not mine or not authed:
                    return None
                # `age_ms` can read 0 for the poll that races the sample, and
                # an unreported session is supposed to have no RTT line; wait
                # for a real reading before comparing the two sides.
                if int((authed[0].get("viewer") or {}).get("age_ms") or 0) <= 0:
                    return None
                if rtt_problem(mine[0], authed[0]) is not None:
                    return None
                return mine

            try:
                rows = await wait_for(
                    rtt_ready, "the session RTT line", timeout=15,
                )
            except Exception:  # noqa: BLE001 - report what the page shows
                host_sessions()
                rows = await page_rows()
                mine = [row for row in rows if row["id"] == session_id]
                fail(
                    (rtt_problem(mine[0], authed[0])
                     if mine and authed else None)
                    or f"session #{session_id} has no RTT line "
                    f"(row {mine[0] if mine else None!r})"
                )
            else:
                session = authed[0]
                row = [r for r in rows if r["id"] == session_id][0]
                if row["no_viewer"]:
                    fail(
                        f"session #{session_id} keeps the '{NO_VIEWER_TEXT}' "
                        f"placeholder after the viewer reported (row {row!r})"
                    )
                ok(f"the session row shows the viewer's reported RTT "
                   f"({row['rtt_text']}, /api/stats "
                   f"{session['viewer']['rtt_ms']} ms) and replaces "
                   f"'{NO_VIEWER_TEXT}'")

            # The same health sample carries the viewer's own receive rate
            # and how many frames it dropped. The quiet sample above
            # reported 12000 B/s and no drops: the row must name the rate
            # and stay silent about drops.
            async def health_ready():
                host_sessions()
                rows = await page_rows()
                mine = [row for row in rows if row["id"] == session_id]
                if not mine or not authed:
                    return None
                viewer = authed[0].get("viewer") or {}
                if int(viewer.get("age_ms") or 0) <= 0:
                    return None
                if viewer_health_problem(mine[0], authed[0]) is not None:
                    return None
                return mine

            try:
                rows = await wait_for(
                    health_ready, "the session viewer health line", timeout=15,
                )
            except Exception:  # noqa: BLE001 - report what the page shows
                host_sessions()
                rows = await page_rows()
                mine = [row for row in rows if row["id"] == session_id]
                fail(
                    (viewer_health_problem(mine[0], authed[0])
                     if mine and authed else None)
                    or f"session #{session_id} has no viewer health line "
                    f"(row {mine[0] if mine else None!r})"
                )
            else:
                session = authed[0]
                row = [r for r in rows if r["id"] == session_id][0]
                ok(f"the session row prints the viewer's receive rate "
                   f"({row['rx_text']}, /api/stats viewer.rx_rate "
                   f"{session['viewer']['rx_rate']} B/s) and hides a zero "
                   "drop count")

            # A viewer that starts dropping frames reports it in the next
            # sample; the row must name the count and follow the new rate.
            await ws.send(json.dumps({
                "type": "viewer", "fps": 30, "dropped": 1, "rx": 48000,
                "rtt": 42,
            }))

            async def lagging_ready():
                host_sessions()
                rows = await page_rows()
                mine = [row for row in rows if row["id"] == session_id]
                if not mine or not authed:
                    return None
                viewer = authed[0].get("viewer") or {}
                if int(viewer.get("dropped") or 0) <= 0:
                    return None
                if viewer_health_problem(mine[0], authed[0]) is not None:
                    return None
                return mine

            try:
                rows = await wait_for(
                    lagging_ready, "the session viewer drop count", timeout=15,
                )
            except Exception:  # noqa: BLE001 - report what the page shows
                host_sessions()
                rows = await page_rows()
                mine = [row for row in rows if row["id"] == session_id]
                fail(
                    (viewer_health_problem(mine[0], authed[0])
                     if mine and authed else None)
                    or f"session #{session_id} has no viewer drop count "
                    f"(row {mine[0] if mine else None!r})"
                )
            else:
                session = authed[0]
                row = [r for r in rows if r["id"] == session_id][0]
                ok(f"the session row names the frames the viewer dropped "
                   f"({row['viewer_dropped_text']}, /api/stats "
                   f"viewer.dropped {session['viewer']['dropped']}) and the "
                   f"new rate ({row['rx_text']})")

            # Back to a healthy sample right away: the host lowers the
            # capture clock while a viewer reports drops, and the checks
            # below expect this quiet viewer's normal cadence.
            await ws.send(json.dumps({
                "type": "viewer", "fps": 30, "dropped": 0, "rx": 12000,
                "rtt": 42,
            }))

            # The host records how long it took from accepting this viewer
            # to putting its first frame on the wire; the row prints that in
            # milliseconds once it exists, matching /api/stats.
            async def first_frame_ready():
                host_sessions()
                rows = await page_rows()
                mine = [row for row in rows if row["id"] == session_id]
                if not mine or not authed:
                    return None
                if int(authed[0].get("first_frame_ms") or 0) <= 0:
                    return None
                if first_frame_problem(mine[0], authed[0]) is not None:
                    return None
                return mine

            try:
                rows = await wait_for(
                    first_frame_ready, "the session first frame line",
                    timeout=15,
                )
            except Exception:  # noqa: BLE001 - report what the page shows
                host_sessions()
                rows = await page_rows()
                mine = [row for row in rows if row["id"] == session_id]
                fail(
                    (first_frame_problem(mine[0], authed[0])
                     if mine and authed else None)
                    or f"session #{session_id} has no first frame line "
                    f"(row {mine[0] if mine else None!r})"
                )
            else:
                session = authed[0]
                row = [r for r in rows if r["id"] == session_id][0]
                ok(f"the session row shows the first frame latency "
                   f"({row['first_frame_text']}, /api/stats "
                   f"{session['first_frame_ms']} ms)")

            # The row counts the input this viewer sent and how long ago the
            # last event arrived; before any event it prints the full card's
            # `暂无输入` placeholder instead of a made-up zero.
            rows = await page_rows()
            mine = [row for row in rows if row["id"] == session_id]
            if not mine or mine[0]["input"] is not None:
                fail(
                    f"session #{session_id} shows input activity before the "
                    f"viewer sent any (row {mine[0] if mine else None!r})"
                )
            elif (not mine[0]["no_input"]
                  or mine[0]["no_input_text"] != NO_INPUT_TEXT):
                fail(
                    f"session #{session_id} does not show '{NO_INPUT_TEXT}' "
                    f"before the viewer sends input "
                    f"(row {mine[0] if mine else None!r})"
                )
            else:
                ok(f"the session row shows '{NO_INPUT_TEXT}' before the "
                   "viewer sends input")

            await ws.send(json.dumps({
                "type": "input", "k": "move", "x": 0.5, "y": 0.5,
            }))

            async def input_ready():
                host_sessions()
                rows = await page_rows()
                mine = [row for row in rows if row["id"] == session_id]
                if not mine or not authed:
                    return None
                if int(authed[0].get("input_events") or 0) <= 0:
                    return None
                if input_problem(mine[0], authed[0]) is not None:
                    return None
                return mine

            try:
                rows = await wait_for(
                    input_ready, "the session input activity line",
                    timeout=15,
                )
            except Exception:  # noqa: BLE001 - report what the page shows
                host_sessions()
                rows = await page_rows()
                mine = [row for row in rows if row["id"] == session_id]
                fail(
                    (input_problem(mine[0], authed[0])
                     if mine and authed else None)
                    or f"session #{session_id} has no input activity line "
                    f"(row {mine[0] if mine else None!r})"
                )
            else:
                session = authed[0]
                row = [r for r in rows if r["id"] == session_id][0]
                if row["no_input"]:
                    fail(
                        f"session #{session_id} keeps the '{NO_INPUT_TEXT}' "
                        f"placeholder after input arrived (row {row!r})"
                    )
                ok(f"the session row counts the input this viewer sent "
                   f"({row['input_text']}, /api/stats "
                   f"input_events {session.get('input_events')}) and replaces "
                   f"'{NO_INPUT_TEXT}'")

            # The row also prints the transport's pressure counts only when
            # the host reports some; a quiet loopback session must not carry
            # a row of zeros. Retry while the page's own two-second poll is
            # one reading behind the host.
            async def pressure_ready():
                host_sessions()
                rows = await page_rows()
                mine = [row for row in rows if row["id"] == session_id]
                if not mine or not authed:
                    return None
                if live_pressure_problem(mine[0], authed[0]) is not None:
                    return None
                return mine

            try:
                rows = await wait_for(
                    pressure_ready, "the session pressure line", timeout=15,
                )
            except Exception:  # noqa: BLE001 - report what the page shows
                host_sessions()
                rows = await page_rows()
                mine = [row for row in rows if row["id"] == session_id]
                fail(
                    (live_pressure_problem(mine[0], authed[0])
                     if mine and authed else None)
                    or f"session #{session_id} has no pressure line "
                    f"(row {mine[0] if mine else None!r})"
                )
            else:
                row = [r for r in rows if r["id"] == session_id][0]
                session = authed[0]
                if row["pressure"] is None:
                    ok("the session row hides pressure counts on a quiet "
                       "session (drops 0, queue 0, control 0)")
                else:
                    ok(f"the session row prints the transport pressure "
                       f"({row['pressure_text']}, /api/stats "
                       f"drops {session.get('egress_drops')}, queue "
                       f"{session.get('backlog_bytes')} B, control "
                       f"{session.get('control_backlog_bytes')} B)")

            # A quiet loopback viewer is under no pressure, so its row must
            # carry no verdict line; the positive path is exercised below with
            # injected readings on the page's own poll.
            rows = await page_rows()
            mine = [row for row in rows if row["id"] == session_id]
            if not mine or pressure_note_problem(mine[0], authed[0]) is not None:
                fail(
                    (pressure_note_problem(mine[0], authed[0])
                     if mine and authed else None)
                    or f"session #{session_id} has no row for its pressure note "
                    f"(row {mine[0] if mine else None!r})"
                )
            else:
                ok("the quiet session row carries no pressure note "
                   "(no drops, no backlog)")

            # A quiet loopback viewer has lost nothing, so its row must not
            # narrate a drop trend; an older core without the windowed rate
            # must not either.
            rows = await page_rows()
            mine = [row for row in rows if row["id"] == session_id]
            if not mine or drop_trend_problem(mine[0], authed[0]) is not None:
                fail(
                    (drop_trend_problem(mine[0], authed[0])
                     if mine and authed else None)
                    or f"session #{session_id} has no row for its drop trend "
                    f"(row {mine[0] if mine else None!r})"
                )
            else:
                ok("the quiet session row carries no drop trend "
                   "(egress_drops 0)")

            # Stop reporting health for longer than six seconds: the row must
            # mark the viewer stale in the same word as the full card, then
            # drop the marker as soon as a sample arrives again.
            await asyncio.sleep(7.0)

            async def stale_ready():
                host_sessions()
                rows = await page_rows()
                mine = [row for row in rows if row["id"] == session_id]
                if not mine or not authed:
                    return None
                if stale_problem(mine[0], authed[0]) is not None:
                    return None
                return mine

            try:
                rows = await wait_for(
                    stale_ready, "the session stale marker", timeout=10,
                )
            except Exception:  # noqa: BLE001 - report what the page shows
                host_sessions()
                rows = await page_rows()
                mine = [row for row in rows if row["id"] == session_id]
                fail(
                    (stale_problem(mine[0], authed[0])
                     if mine and authed else None)
                    or f"session #{session_id} has no stale marker "
                    f"(row {mine[0] if mine else None!r})"
                )
            else:
                row = [r for r in rows if r["id"] == session_id][0]
                ok(f"the session row marks the viewer stale after seven "
                   f"silent seconds ({row['stale_text']!r}, /api/stats "
                   f"viewer age_ms {authed[0]['viewer']['age_ms']})")

            await ws.send(json.dumps({
                "type": "viewer", "fps": 30, "dropped": 0, "rx": 13000,
                "rtt": 44,
            }))

            async def fresh_ready():
                host_sessions()
                rows = await page_rows()
                mine = [row for row in rows if row["id"] == session_id]
                if not mine or not authed:
                    return None
                if stale_problem(mine[0], authed[0]) is not None:
                    return None
                return mine

            try:
                rows = await wait_for(
                    fresh_ready, "the session stale marker to clear",
                    timeout=10,
                )
            except Exception:  # noqa: BLE001 - report what the page shows
                host_sessions()
                rows = await page_rows()
                mine = [row for row in rows if row["id"] == session_id]
                fail(
                    (stale_problem(mine[0], authed[0])
                     if mine and authed else None)
                    or f"session #{session_id} kept its stale marker "
                    f"(row {mine[0] if mine else None!r})"
                )
            else:
                ok("the session row clears the stale marker once the viewer "
                   "reports health again")

            # Frame acknowledgements: the protocol viewer above never claimed
            # `frame_ack`, so the row stays silent on the host's own reading.
            # The pressure scenarios below also inject the ack fields, so this
            # checks the hidden case before any override is in place.
            rows = await page_rows()
            mine = [row for row in rows if row["id"] == session_id]
            if not mine:
                fail(f"session #{session_id} disappeared from the page")
            elif viewer_ack_problem(mine[0], authed[0]) is not None or \
                    viewer_ack_cadence_problem(mine[0], authed[0]) is not None:
                fail(
                    viewer_ack_problem(mine[0], authed[0])
                    or viewer_ack_cadence_problem(mine[0], authed[0])
                    or f"session #{session_id} shows an ack reading "
                    f"on a viewer that sends no acknowledgements "
                    f"(row {mine[0]!r})"
                )
            else:
                ok("the session row hides unpainted frames and cadence on a "
                   "viewer without frame acknowledgements")

            # Exercise the positive path of the verdict line: a quiet loopback
            # viewer never loses frames, so rewrite the page's next /api/stats
            # poll for this session with each pressure combination in turn and
            # check the row renders the full card's words. The first three
            # scenarios also inject painted-frame acknowledgement fields
            # (the third a slow, lapsed cadence) so the ack and cadence rows
            # are checked without an extra poll; the last two do not, so the
            # rows must hide again. Restore afterwards and wait until the row
            # reflects the host's own reading again.
            await cdp.eval(PRESSURE_INJECT_JS)
            base_viewer = dict((authed[0].get("viewer") or {}))

            def ack_viewer(inflight: int, window: int) -> dict:
                viewer = dict(base_viewer)
                viewer.update({
                    "frame_ack": True, "inflight_frames": inflight,
                    "ack_window": window, "ack_interval_ms": 130,
                    "ack_age_ms": 120,
                })
                return viewer

            def slow_lapsed_viewer() -> dict:
                # A once-a-second painter whose last ack is already past the
                # host's 3 s stale window: window narrowed to one, ack lapsed.
                viewer = dict(base_viewer)
                viewer.update({
                    "frame_ack": True, "inflight_frames": 0,
                    "ack_window": 1, "ack_interval_ms": 1000,
                    "ack_age_ms": 3500,
                })
                return viewer

            scenarios = [
                ("queue",
                 {"egress_drops": 0, "backlog_bytes": 600 * 1024,
                  "control_backlog_bytes": 0, "drop_rate_per_min": 0,
                  "viewer": ack_viewer(2, 3)},
                 "画面排队 600 KiB", 2, 3),
                ("control",
                 {"egress_drops": 0, "backlog_bytes": 0,
                  "control_backlog_bytes": 64, "drop_rate_per_min": 0,
                  "viewer": ack_viewer(3, 3)},
                 "控制通道排队 64 字节", 3, 3),
                ("cadence",
                 {"egress_drops": 0, "backlog_bytes": 0,
                  "control_backlog_bytes": 0, "drop_rate_per_min": 0,
                  "viewer": slow_lapsed_viewer()},
                 "确认间隔 1.0 s · 上次确认 3.5 s 前", 0, 1),
                ("drops",
                 {"egress_drops": 4, "backlog_bytes": 0,
                  "control_backlog_bytes": 0, "drop_rate_per_min": None},
                 "已丢弃 4 帧", None, None),
                ("drops",
                 {"egress_drops": 3, "backlog_bytes": 614400,
                  "control_backlog_bytes": 64, "drop_rate_per_min": 120},
                 "每分钟丢 120 帧", None, None),
            ]
            for level, fields, want_text, ack_inflight, ack_window in scenarios:
                spec = {"id": session_id, "fields": fields}
                await cdp.eval(
                    "(() => { window.__molinkProbeFetch.override = "
                    + json.dumps(spec) + "; return true })()"
                )
                fake = dict(authed[0])
                for key, value in fields.items():
                    if value is None:
                        fake.pop(key, None)
                    else:
                        fake[key] = value

                async def note_ready():
                    rows = await page_rows()
                    mine = [row for row in rows if row["id"] == session_id]
                    if not mine:
                        return None
                    if pressure_note_problem(mine[0], fake) is not None:
                        return None
                    if (ack_inflight is not None
                            and viewer_ack_problem(mine[0], fake) is not None):
                        return None
                    if viewer_ack_cadence_problem(mine[0], fake) is not None:
                        return None
                    return mine

                try:
                    matched = await wait_for(
                        note_ready, f"the injected {level} pressure note",
                        timeout=10,
                    )
                except Exception:  # noqa: BLE001 - report what the page shows
                    rows = await page_rows()
                    mine = [row for row in rows if row["id"] == session_id]
                    fail(
                        (pressure_note_problem(mine[0], fake)
                         if mine else None)
                        or (viewer_ack_problem(mine[0], fake)
                            if mine and ack_inflight is not None else None)
                        or (viewer_ack_cadence_problem(mine[0], fake)
                            if mine else None)
                        or f"session #{session_id} shows no {want_text!r} "
                        f"reading for {fields} "
                        f"(row {mine[0] if mine else None!r})"
                    )
                else:
                    ok(f"the session row shows the injected {level} reading "
                       f"({want_text!r}, /api/stats {fields})")
                    if ack_inflight and ack_window is not None:
                        ok(f"the session row shows the unpainted pictures "
                           f"('未涂帧 {ack_inflight}/{ack_window}', "
                           f"held={'1' if ack_inflight >= ack_window else '0'}"
                           f", /api/stats inflight_frames {ack_inflight} "
                           f"ack_window {ack_window})")
                    row = matched[0]
                    if row.get("cadence") is not None:
                        ok(f"the session row shows the acknowledgement "
                           f"cadence ({row.get('cadence_text')!r}, "
                           f"interval/age {row['cadence']}, "
                           f"lapsed={row.get('cadence_lapsed')}, "
                           f"/api/stats viewer {fake.get('viewer')})")

            await cdp.eval(
                "(() => { window.__molinkProbeFetch.override = null; "
                "return true })()"
            )
            host_sessions()

            async def note_cleared():
                rows = await page_rows()
                mine = [row for row in rows if row["id"] == session_id]
                if not mine or not authed:
                    return None
                if pressure_note_problem(mine[0], authed[0]) is not None:
                    return None
                return mine

            try:
                await wait_for(
                    note_cleared, "the injected pressure note to clear",
                    timeout=10,
                )
            except Exception:  # noqa: BLE001 - report what the page shows
                rows = await page_rows()
                mine = [row for row in rows if row["id"] == session_id]
                fail(
                    (pressure_note_problem(mine[0], authed[0])
                     if mine and authed else None)
                    or f"session #{session_id} kept the injected pressure note "
                    f"(row {mine[0] if mine else None!r})"
                )
            else:
                ok("the session row drops the injected pressure note once the "
                   "host's own reading returns")
                rows = await page_rows()
                mine = [row for row in rows if row["id"] == session_id]
                if not mine or viewer_ack_problem(mine[0], authed[0]) is not None:
                    fail(
                        (viewer_ack_problem(mine[0], authed[0])
                         if mine and authed else None)
                        or f"session #{session_id} kept an unpainted-frames "
                        f"row on a viewer that sends no acknowledgements "
                        f"(row {mine[0] if mine else None!r})"
                    )
                else:
                    ok("the session row hides unpainted frames again on a "
                       "viewer without frame acknowledgements")
            await cdp.eval(
                "(() => { if (window.__molinkProbeFetch) { "
                "window.fetch = window.__molinkProbeFetch.real; "
                "delete window.__molinkProbeFetch; } return true })()"
            )

            clicked = await cdp.eval(KICK_JS % session_id)
            if clicked != "clicked":
                fail(f"the disconnect button could not be clicked ({clicked})")
            else:
                ok("the page disconnect button for that row was clicked")

            closed = None
            close_deadline = time.time() + 6
            try:
                while time.time() < close_deadline:
                    await asyncio.wait_for(ws.recv(), timeout=3)
            except ConnectionClosed as error:
                closed = error
            except asyncio.TimeoutError:
                pass
            if closed is None:
                fail("the viewer socket stayed open after the page kick")
            else:
                print(f"probe: close code={ws.close_code} "
                      f"reason={ws.close_reason}", flush=True)
                if ws.close_code != 1008 or ws.close_reason != "kicked by host":
                    fail(
                        "the viewer was closed with "
                        f"{ws.close_code} {ws.close_reason!r}, not "
                        "1008 'kicked by host'"
                    )
                else:
                    ok("the viewer socket closed with 1008 kicked by host")

            try:
                await wait_for(
                    lambda: _rows_empty(cdp, ROWS_JS),
                    "the kicked row to disappear", timeout=8,
                )
                ok("the kicked session row disappeared from the page")
            except Exception as error:  # noqa: BLE001 - reported as failure
                fail(f"the kicked row stayed in the page: {error}")

            def stats_empty() -> bool:
                stats = get_json(core.port, "/api/stats", token)
                return not any(
                    int(session.get("id", 0)) == session_id
                    for session in stats.get("sessions") or []
                )

            await wait_for(stats_empty, "the kicked session to leave stats",
                           timeout=8)
            ok("the kicked session left /api/stats")

            def kicked_log() -> bool:
                return any("session.kick" in line
                           for line in host_log_lines(core.logs))

            await wait_for(kicked_log, "the session.kick diag line", timeout=8)
            ok("the host diagnostic log recorded a session.kick line")
        finally:
            await ws.close()
    except Exception as error:  # noqa: BLE001 - reported in the verdict
        fail(f"{type(error).__name__}: {error}")
    finally:
        if chrome_proc is not None and chrome_proc.poll() is None:
            chrome_proc.terminate()
            try:
                chrome_proc.wait(timeout=5)
            except subprocess.TimeoutExpired:
                chrome_proc.kill()
        core.stop()

    if args.json:
        Path(args.json).write_text(
            json.dumps(result, indent=2, sort_keys=True) + "\n")
    if result["failures"]:
        print("SESSION KICK PAGE PROBE: FAIL", file=sys.stderr)
        return 1
    print("SESSION KICK PAGE PROBE: PASS")
    return 0


async def _rows_empty(cdp: Cdp, script: str) -> bool:
    return len(session_rows(await cdp.eval(script))) == 0


def main() -> None:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--core", default="backend/build/molink-core")
    parser.add_argument("--web-root", default="frontend/dist")
    parser.add_argument("--chrome", default=None)
    parser.add_argument("--width", type=int, default=1280)
    parser.add_argument("--height", type=int, default=900)
    parser.add_argument("--json", default=None)
    parser.add_argument(
        "--capture",
        action="store_true",
        help="use the real screen source instead of synthetic frames "
             "(local X11 check; the CI run stays synthetic)",
    )
    parser.add_argument("--self-test", action="store_true",
                        help="check the page row verdict without a browser")
    args = parser.parse_args()
    if args.self_test:
        sys.exit(self_test())
    sys.exit(asyncio.run(run(args)))


if __name__ == "__main__":
    main()
