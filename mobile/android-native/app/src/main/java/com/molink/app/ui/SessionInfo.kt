package com.molink.app.ui

import com.molink.app.net.formatThroughput

/// One labelled line on the session detail page.
internal data class InfoRow(val label: String, val value: String)

/// A titled group of rows. The page draws one card per section.
internal data class InfoSection(val title: String, val rows: List<InfoRow>)

/// Everything the detail page says about one session, flattened into plain
/// values so the page, the copied diagnostics and the unit tests read the same
/// source. The composable fills it from the live connection state; nothing in
/// this file touches Android, so the formatting is testable on the JVM.
internal data class SessionFacts(
    val appVersion: String,
    val androidLabel: String,
    val phoneModel: String,
    /// The name the user gave this host, falling back to its address.
    val hostName: String,
    val address: String,
    /// The grouped device ID when the address is one, otherwise empty.
    val deviceId: String,
    /// 已连接 / 重连中（第 2 次）/ 连接失败 / 正在连接…
    val stateLabel: String,
    /// Seconds since the current socket said `welcome`; negative while there
    /// is no live session.
    val uptimeSeconds: Long,
    val sessionCount: Int,
    val sessionLimit: Int,
    val screenWidth: Int,
    val screenHeight: Int,
    val displayLabel: String,
    val displayIndex: Int,
    val displayCount: Int,
    /// The decoder that is actually painting (`vp9`, `h264`, `deflate-bgra`),
    /// empty before the first frame.
    val codec: String,
    val fps: Int,
    val kbps: Int,
    val latencyMs: Int?,
    val network: String,
    val tier: String,
    /// What the host acknowledged for the current preset, empty before it does.
    val applied: String,
    val hostService: String,
    val hostVersion: String,
    val captureBackend: String,
    val tileCodec: String,
    val push: Boolean,
    val streamCodecs: List<String>,
) {
    val resolution: String
        get() = if (screenWidth > 0 && screenHeight > 0) "${screenWidth}×${screenHeight}" else "等待首帧"

    val codecText: String get() = codec.ifBlank { "未开始解码" }

    val throughput: String get() = if (kbps > 0) formatThroughput(kbps) else "—"

    val latencyText: String get() = latencyMs?.let { "$it ms" } ?: "测量中"

    val hostLine: String get() = listOf(hostService, hostVersion).filter { it.isNotBlank() }
        .joinToString(" ").ifBlank { "—" }

    val tierText: String get() = if (applied.isBlank()) tier else "$tier（主机应用 $applied）"
}

internal object SessionInfo {
    /// `hh:mm:ss` for a session length. Days are folded into hours: a phone
    /// that held one host for a day is a story worth telling, not a date.
    fun clock(seconds: Long): String {
        val total = seconds.coerceAtLeast(0)
        val hours = total / 3600
        val minutes = (total % 3600) / 60
        val secs = total % 60
        return String.format(java.util.Locale.US, "%02d:%02d:%02d", hours, minutes, secs)
    }

    fun sections(f: SessionFacts): List<InfoSection> {
        // A host the user never renamed is labelled by its address; printing
        // that address twice would make one row say nothing.
        val connection = mutableListOf<InfoRow>()
        if (f.hostName.isNotBlank() && f.hostName != f.address) {
            connection.add(InfoRow("主机名", f.hostName))
            connection.add(InfoRow("地址", f.address))
        } else {
            connection.add(InfoRow("主机", f.address))
        }
        if (f.deviceId.isNotBlank()) connection.add(InfoRow("设备 ID", f.deviceId))
        connection.add(
            InfoRow(
                "状态",
                if (f.uptimeSeconds >= 0) "${f.stateLabel} · ${clock(f.uptimeSeconds)}"
                else f.stateLabel,
            ),
        )
        connection.add(InfoRow("本机会话", "${f.sessionCount} / ${f.sessionLimit} 路"))

        val picture = mutableListOf(
            InfoRow("分辨率", f.resolution),
            InfoRow("解码", f.codecText),
            InfoRow("帧率", if (f.fps > 0) "${f.fps} fps" else "—"),
            InfoRow("码率", f.throughput),
        )
        if (f.displayCount > 1) {
            picture.add(
                InfoRow("显示器", "${f.displayLabel}（${f.displayIndex + 1}/${f.displayCount}）"),
            )
        }

        val link = mutableListOf(
            InfoRow("网络", f.network),
            InfoRow("画质", f.tierText),
            InfoRow("延迟", f.latencyText),
        )

        val host = mutableListOf(
            InfoRow("版本", f.hostLine),
            InfoRow("采集", f.captureBackend.ifBlank { "—" }),
            InfoRow("瓦片编码", f.tileCodec.ifBlank { "—" }),
            InfoRow("帧推送", if (f.push) "开" else "关"),
        )
        // `tiles` is one of the host's advertised paths, not a video codec;
        // listing it beside vp9/h264 reads as a third encoder.
        val codecs = f.streamCodecs.filter { it != "tiles" }
        if (codecs.isNotEmpty()) host.add(InfoRow("视频编码", codecs.joinToString(" / ")))

        val about = listOf(
            InfoRow("客户端", "moLink ${f.appVersion}"),
            InfoRow("系统", f.androidLabel),
            InfoRow("设备", f.phoneModel.ifBlank { "—" }),
        )

        return listOf(
            InfoSection("连接", connection),
            InfoSection("画面", picture),
            InfoSection("链路", link),
            InfoSection("主机", host),
            InfoSection("本机", about),
        )
    }

    /// The block the copy button puts on the phone clipboard: eight short lines
    /// with the values a bug report needs (client/host versions, the address,
    /// the codec path and the link). It deliberately carries no verification
    /// code and no clipboard content.
    fun diagnostics(f: SessionFacts): String = buildString {
        append("moLink ").append(f.appVersion)
        append(" · ").append(f.androidLabel)
        append(" · ").append(f.phoneModel)
        append('\n')
        append("主机 ").append(f.hostName.ifBlank { f.address })
        if (f.hostName.isNotBlank() && f.hostName != f.address) {
            append('\n').append("地址 ").append(f.address)
        }
        if (f.deviceId.isNotBlank()) append(" · 设备 ID ").append(f.deviceId)
        append('\n')
        append("状态 ").append(f.stateLabel)
        if (f.uptimeSeconds >= 0) append(" ").append(clock(f.uptimeSeconds))
        append(" · 会话 ").append(f.sessionCount).append('/').append(f.sessionLimit).append('\n')
        append("画面 ").append(f.resolution)
        // One screen has no choice to report; a monitor count on every line
        // would only add noise to the common case.
        if (f.displayCount > 1) {
            append(" · 显示器 ").append(f.displayLabel).append(' ')
                .append(f.displayIndex + 1).append('/').append(f.displayCount)
        }
        append('\n')
        append("解码 ").append(f.codecText)
        append(" · ").append(if (f.fps > 0) "${f.fps} fps" else "帧率 —")
        append(" · ").append(f.throughput)
        append(" · 延迟 ").append(f.latencyMs?.let { "$it ms" } ?: "测量中")
        append('\n')
        append("网络 ").append(f.network)
        append(" · 画质 ").append(f.tierText)
        append('\n')
        append("主机 ").append(f.hostLine)
        append(" · 采集 ").append(f.captureBackend.ifBlank { "—" })
        append(" · 瓦片 ").append(f.tileCodec.ifBlank { "—" })
        append(" · 推流 ").append(if (f.push) "开" else "关")
    }
}
