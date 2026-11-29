package com.molink.remote

import android.content.ClipData
import android.content.ClipboardManager
import android.content.Context
import android.webkit.JavascriptInterface

/**
 * The JSON envelope exchanged with the page for `window.MolinkClipboard`.
 *
 * Responses are small objects; the page parses `ok` first and only then looks
 * at `text` (get) or `error` (both). Kept free of Android types so the exact
 * wire format is a JVM test.
 */
object ClipboardJson {

    /** The page is not the host's own session document; never touch the OS
     * clipboard for it. */
    const val ERROR_UNTRUSTED = "untrusted"

    /** Android 10+ returns an empty clipboard (or refuses the read) while the
     * app has no input focus; the page shows the "copy once first" hint. */
    const val ERROR_BACKGROUND = "background"

    const val ERROR_UNAVAILABLE = "unavailable"

    fun getResult(text: String): String =
        "{\"ok\":true,\"text\":${quote(text)}}"

    fun setResult(): String = "{\"ok\":true}"

    fun error(code: String): String = "{\"ok\":false,\"error\":${quote(code)}}"

    /** JSON string literal (RFC 8259 escaping; non-ASCII stays literal). */
    fun quote(value: String): String {
        val out = StringBuilder(value.length + 2)
        out.append('"')
        for (ch in value) {
            when (ch) {
                '"' -> out.append("\\\"")
                '\\' -> out.append("\\\\")
                '\n' -> out.append("\\n")
                '\r' -> out.append("\\r")
                '\t' -> out.append("\\t")
                '\b' -> out.append("\\b")
                '\u000C' -> out.append("\\f")
                else -> if (ch < ' ') {
                    out.append(String.format("\\u%04x", ch.code))
                } else {
                    out.append(ch)
                }
            }
        }
        out.append('"')
        return out.toString()
    }
}

/**
 * `window.MolinkClipboard` for the Android shell.
 *
 * [getText] and [setText] both return a JSON string (see [ClipboardJson]);
 * the page parses it instead of relying on a JS exception crossing the
 * bridge. Calls arrive on WebView's JavaBridge thread, so [foreground] and
 * [trusted] must be safe to read from there (they are plain volatile flags).
 */
class MolinkClipboard(
    private val context: Context,
    private val trusted: () -> Boolean,
    private val foreground: () -> Boolean,
) {

    @JavascriptInterface
    fun getText(): String {
        if (!trusted()) return ClipboardJson.error(ClipboardJson.ERROR_UNTRUSTED)
        // Android 10+ only answers the focused app. Saying so is better than
        // returning "" and letting the page send an empty paste to the host.
        if (!foreground()) return ClipboardJson.error(ClipboardJson.ERROR_BACKGROUND)
        val manager = manager() ?: return ClipboardJson.error(ClipboardJson.ERROR_UNAVAILABLE)
        return try {
            val clip = manager.primaryClip
            val text = if (clip == null || clip.itemCount == 0) {
                ""
            } else {
                clip.getItemAt(0).text?.toString().orEmpty()
            }
            ClipboardJson.getResult(text)
        } catch (_: SecurityException) {
            ClipboardJson.error(ClipboardJson.ERROR_BACKGROUND)
        } catch (_: Exception) {
            ClipboardJson.error(ClipboardJson.ERROR_UNAVAILABLE)
        }
    }

    @JavascriptInterface
    fun setText(text: String?): String {
        if (!trusted()) return ClipboardJson.error(ClipboardJson.ERROR_UNTRUSTED)
        val manager = manager() ?: return ClipboardJson.error(ClipboardJson.ERROR_UNAVAILABLE)
        return try {
            manager.setPrimaryClip(
                ClipData.newPlainText(context.getString(R.string.app_name), text.orEmpty()),
            )
            ClipboardJson.setResult()
        } catch (_: SecurityException) {
            ClipboardJson.error(ClipboardJson.ERROR_BACKGROUND)
        } catch (_: Exception) {
            ClipboardJson.error(ClipboardJson.ERROR_UNAVAILABLE)
        }
    }

    private fun manager(): ClipboardManager? =
        context.getSystemService(Context.CLIPBOARD_SERVICE) as? ClipboardManager
}
