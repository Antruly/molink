package com.molink.app.notify

import com.molink.app.net.ConnectionState
import com.molink.app.net.FailureKind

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
    /// The session page's full sentence, shown when the row is pulled open.
    /// Empty when there is nothing more to say than `status`.
    val detail: String = "",
    /// The row carries a 重试 action: the session is waiting, and one tap
    /// restarts it without opening the page first.
    val retryable: Boolean = false,
) {
    val title: String get() = label.ifBlank { address }
}

data class NoticeStatus(
    val text: String,
    val needsAttention: Boolean,
    val detail: String = "",
)

/// The session's state as one short line. The session page carries the full
/// explanation; the shade only has room for "what is it doing right now", so a
/// picture that is up reads 已连接 plus its resolution, and a refusal reads one
/// of the two credentials the user can actually supply. A broken session adds
/// *why* -- "未连接" alone tells nobody whether to switch on LAN access on the
/// host or to fix a typo -- and keeps the long advice for the expanded row.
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
    is ConnectionState.Reconnecting -> NoticeStatus(
        "重连中 · 第 ${state.attempt} 次",
        false,
        readableReason(state.reason),
    )
    is ConnectionState.Failed -> NoticeStatus(
        failureLine(state),
        true,
        state.message,
    )
}

/// A refusal that a code can fix is named by the credential it wants; the
/// rest say which door is shut, because that is the only thing the user can
/// act on away from the app.
private fun failureLine(state: ConnectionState.Failed): String = when {
    state.needsTotp -> "需要动态验证码"
    state.needsCode -> "需要验证码"
    else -> when (state.kind) {
        FailureKind.Offline -> "未连接 · 连不上主机"
        FailureKind.AccessDenied -> "未连接 · 局域网访问关闭"
        FailureKind.Directory -> "未连接 · ID 查不到地址"
        FailureKind.BadAddress -> "未连接 · 地址格式不正确"
        FailureKind.HostRefused -> "未连接 · 主机拒绝连接"
        FailureKind.Unknown -> "未连接"
    }
}

/// Reconnect reasons are already short phrases in Chinese ("仍连不上主机"),
/// but the network callback also feeds internal tokens ("network"). Only a
/// reason written for a person belongs under the row.
private fun readableReason(reason: String): String =
    reason.takeIf { text -> text.any { it.code > 0x2E7F } }?.trim().orEmpty()

fun noticeRow(address: String, label: String, state: ConnectionState): NoticeRow {
    val status = noticeStatus(state)
    return NoticeRow(
        address = address,
        label = label,
        status = status.text,
        needsAttention = status.needsAttention,
        detail = status.detail,
        retryable = canRetry(state),
    )
}

/// Whether the shade can restart the session on its own. A refusal that a
/// retry can actually fix qualifies (offline host, LAN access switched on
/// since, directory back up). The two credential failures do not: they want
/// digits typed into the session page, and a button that re-dials without them
/// would fail in the same way and look broken. A reconnect already waiting out
/// its backoff qualifies too -- one tap skips the wait.
fun canRetry(state: ConnectionState): Boolean = when (state) {
    is ConnectionState.Failed -> !state.needsCode && !state.needsTotp
    is ConnectionState.Reconnecting -> true
    else -> false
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

/// Request codes for the row's two actions. They must differ from `noticeId`
/// (and from each other) or the PendingIntents replace one another and a tap
/// on 断开 would open the session instead.
fun stopId(address: String): Int = 0x5D0000 or (address.hashCode() and 0xFFFF)

fun retryId(address: String): Int = 0x6D0000 or (address.hashCode() and 0xFFFF)
