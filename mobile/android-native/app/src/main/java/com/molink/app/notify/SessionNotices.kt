package com.molink.app.notify

import com.molink.app.net.ConnectionState

/// One row in the foreground notification: a live session and the two facts a
/// phone user needs at a glance -- which host, and whether it still has a
/// picture. Built from the registry's state so the shade is as current as the
/// home page; kept free of Android types so the copy rules can be unit tested.
data class NoticeRow(
    val address: String,
    val label: String,
    val status: String,
    /// A session that stopped working on its own (host gone, code needed).
    /// Those rows go to the alert channel; healthy ones stay silent.
    val needsAttention: Boolean,
) {
    val title: String get() = label.ifBlank { address }
}

data class NoticeStatus(val text: String, val needsAttention: Boolean)

/// The session's state as one short line. The session page carries the full
/// explanation; the shade only has room for "what is it doing right now", so a
/// picture that is up reads 已连接 plus its resolution, and a refusal reads one
/// of the two credentials the user can actually supply.
fun noticeStatus(state: ConnectionState): NoticeStatus = when (state) {
    is ConnectionState.Idle -> NoticeStatus("未开始连接", false)
    is ConnectionState.Connecting -> NoticeStatus("正在连接…", false)
    is ConnectionState.Connected -> {
        val session = state.session
        val size = if (session.screenWidth > 0 && session.screenHeight > 0) {
            " · ${session.screenWidth}×${session.screenHeight}"
        } else {
            ""
        }
        NoticeStatus("已连接$size", false)
    }
    is ConnectionState.Reconnecting -> NoticeStatus("重连中 · 第 ${state.attempt} 次", false)
    is ConnectionState.Failed -> when {
        state.needsTotp -> NoticeStatus("需要动态验证码", true)
        state.needsCode -> NoticeStatus("需要验证码", true)
        else -> NoticeStatus("未连接", true)
    }
}

fun noticeRow(address: String, label: String, state: ConnectionState): NoticeRow {
    val status = noticeStatus(state)
    return NoticeRow(address, label, status.text, status.needsAttention)
}

/// The group header's line: how many sessions are held, and how many of them
/// want the user (a failed one is the only kind worth interrupting for).
fun summaryText(rows: List<NoticeRow>): String {
    if (rows.isEmpty()) return ""
    val attention = rows.count { it.needsAttention }
    if (attention > 0) return "${rows.size} 个会话 · $attention 个需要处理"
    return if (rows.size == 1) {
        "1 个会话正在进行，点击返回。"
    } else {
        "${rows.size} 个会话正在进行，点击返回。"
    }
}

/// A notification id that follows the host, not its position in the list, so a
/// row is updated in place instead of blinking when another session joins or
/// leaves. Two addresses sharing the low 16 bits of their hash would collide;
/// the caller cancels by the exact address it no longer holds, so a stale row
/// can never outlive its session.
fun noticeId(address: String): Int = 0x4D0000 or (address.hashCode() and 0xFFFF)

fun stopId(address: String): Int = 0x5D0000 or (address.hashCode() and 0xFFFF)
