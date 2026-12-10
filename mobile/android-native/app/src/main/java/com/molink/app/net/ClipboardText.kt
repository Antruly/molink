package com.molink.app.net

/// Copy/paste policy shared by the clipboard panel and the socket code.
///
/// Kept pure so the size cap and the preview rules can be tested on the JVM:
/// the panel itself needs Android's ClipboardManager, which is not available
/// under `testDebugUnitTest`.
object ClipboardText {
    /// The host rejects a `clipboard set` above 192 KiB with
    /// `clipboard_too_large`. Refuse the same text here so the user gets a
    /// reason before a socket write the host would bounce.
    const val MAX_BYTES = 192 * 1024

    fun byteSize(text: String): Int = text.toByteArray(Charsets.UTF_8).size

    /// null when the text may be sent, otherwise a short Chinese reason.
    /// Empty text is not an error worth a toast: there is simply nothing to
    /// put on the host clipboard.
    fun sendable(text: String): String? = when {
        text.isEmpty() -> "没有可发送的文本。"
        byteSize(text) > MAX_BYTES -> "文本超过 192 KB，主机不接受。"
        else -> null
    }

    /// A short single-block preview: newlines and runs of blanks are folded so
    /// a copied log file does not turn the panel into a wall of blank lines.
    fun preview(text: String, limit: Int = 400): String {
        val folded = text
            .replace("\r\n", "\n")
            .replace('\r', '\n')
            .lines()
            .joinToString(" ") { it.trim() }
            .replace(Regex("[ \t]{2,}"), " ")
            .trim()
        return when {
            folded.isEmpty() -> ""
            folded.length <= limit -> folded
            else -> folded.take(limit).trimEnd() + "…"
        }
    }

    /// `3 字 · 9 字节`: what a user counts, and what the wire carries for a
    /// Chinese string.
    fun summary(text: String): String = "${text.length} 字 · ${byteSize(text)} 字节"
}
