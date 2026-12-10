package com.molink.app.store

/// Copy and the one rule behind the settings page's 后台运行 card.
///
/// A session lives in a foreground service, but the system's battery
/// optimisation (Doze, app standby) still restricts network access once the
/// screen is off, and many phone makers reclaim the process on top of that.
/// The user's own switch is the system's "don't optimise" whitelist, so this
/// page states which side of it the app is on and sends the user there; it
/// never keeps a flag of its own that could disagree with the system.
object BackgroundKeep {

    /// Short state shown beside the button.
    fun stateLabel(exempt: Boolean): String =
        if (exempt) "已加入白名单" else "省电策略可能限制后台连接"

    /// What the state means for a running session.
    fun description(exempt: Boolean): String =
        if (exempt) {
            "系统不再为省电限制 moLink 的后台网络；锁屏后会话更不容易被断开。"
        } else {
            "锁屏或切到后台一段时间后，系统省电会限制网络、可能回收进程，导致会话掉线。" +
                "把 moLink 加入电池优化白名单可以避免。"
        }

    fun buttonLabel(exempt: Boolean): String = if (exempt) "查看" else "去设置"

    /// The home page card appears only when a background connection is at
    /// stake: a live or reconnecting session, and an app the system is still
    /// free to throttle. A failed card protects nothing, and an exempt app has
    /// nothing to fix.
    fun showHomeCard(exempt: Boolean, liveSessions: Int): Boolean =
        !exempt && liveSessions > 0
}
