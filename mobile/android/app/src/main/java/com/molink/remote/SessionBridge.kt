package com.molink.remote

import android.webkit.JavascriptInterface

/**
 * Why the page says the session ended; mirrors `SHELL_SESSION_END_REASONS`
 * in frontend/src/lib/shell-session.ts.
 *
 * Only a terminal state is ever reported: a transient disconnect that the page
 * is still retrying must not reach the shell, otherwise the foreground service
 * would die mid-reconnect.
 */
enum class SessionEndReason(val wire: String) {
    /** The host closed the session on purpose (1000/1008, terminal failure). */
    CLOSE("close"),

    /** Wrong code, locked host, denied access or host-only policy. */
    UNAUTHORIZED("unauthorized"),

    /** The quick reconnect attempts all failed; the page shows "disconnected". */
    GAVE_UP("gave_up"),

    /** The user closed the tab / logged out. */
    USER("user"),
}

/**
 * Pure parsing for the `window.MolinkSession` calls. Kept free of Android
 * types so the exact contract is exercised by the JVM tests.
 */
object SessionBridge {

    /** A device name is a short label; a malicious host cannot grow the
     * preferences file without bound. */
    const val MAX_HOST_NAME = 120

    /**
     * Unknown or missing reasons degrade to [SessionEndReason.CLOSE]: the page
     * only calls `ended` on a terminal path, so the session really is over;
     * the reason only decides which wording the shell shows.
     */
    fun parseEndReason(raw: String?): SessionEndReason {
        val value = raw?.trim()?.lowercase().orEmpty()
        return SessionEndReason.entries.firstOrNull { it.wire == value }
            ?: SessionEndReason.CLOSE
    }

    /**
     * A device name with surrounding whitespace removed. An empty result means
     * "no name": the caller must leave an existing recent-host label alone
     * instead of replacing it with nothing.
     */
    fun cleanHostName(raw: String?): String {
        val value = raw?.trim().orEmpty()
        return if (value.length <= MAX_HOST_NAME) value else value.take(MAX_HOST_NAME)
    }
}

/**
 * `window.MolinkSession` for the Android shell.
 *
 * Calls arrive on WebView's JavaScript bridge thread. Both callbacks are
 * expected to hop to the main thread themselves: [ended] stops a service and
 * touches the status bar, [hostName] writes preferences.
 */
class MolinkSessionBridge(
    private val trusted: () -> Boolean,
    private val onEnded: (SessionEndReason) -> Unit,
    private val onHostName: (String) -> Unit,
) {

    @JavascriptInterface
    fun ended(reason: String?) {
        if (!trusted()) return
        onEnded(SessionBridge.parseEndReason(reason))
    }

    @JavascriptInterface
    fun hostName(name: String?) {
        if (!trusted()) return
        val label = SessionBridge.cleanHostName(name)
        // Empty is not a name; writing it would erase the label a previous
        // connection already learned.
        if (label.isEmpty()) return
        onHostName(label)
    }
}
