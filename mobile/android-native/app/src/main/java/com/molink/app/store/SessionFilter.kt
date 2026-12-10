package com.molink.app.store

import com.molink.app.net.ConnectionState

/// How the home page's session list is trimmed. Several hosts can be open at
/// once; when one of them died the others stay usable, but the dead card takes
/// the space and the eye. The default shows everything so a socket is never
/// silently forgotten; 仅活动 folds away the cards with no picture behind them.
enum class SessionFilter(val wire: String, val label: String) {
    ALL("all", "全部"),
    ACTIVE("active", "仅活动"),
    ;

    fun shows(state: ConnectionState?): Boolean = when (this) {
        ALL -> true
        // 活动 means the socket is still working towards a picture: connected,
        // dialling, or reconnecting with the last frame left on screen. A
        // failed session has neither a socket nor a picture; 全部 still lists
        // it so it can be retried or dropped.
        ACTIVE -> state is ConnectionState.Connected ||
            state is ConnectionState.Connecting ||
            state is ConnectionState.Reconnecting
    }

    companion object {
        fun fromWire(raw: String?): SessionFilter =
            entries.firstOrNull { it.wire == raw } ?: ALL
    }
}
