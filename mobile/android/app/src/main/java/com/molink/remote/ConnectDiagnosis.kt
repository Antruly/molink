package com.molink.remote

import java.net.ConnectException
import java.net.NoRouteToHostException
import java.net.UnknownHostException
import javax.net.ssl.SSLException

/**
 * Turns "the phone could not open the host's web UI" into one actionable
 * message.
 *
 * This is deliberately plain Kotlin with no Android types: the mapping runs as
 * a JVM unit test. [Result.messageRes] is an `R.string` id and [Result.args]
 * are its format arguments, so the caller only has to call `getString`.
 */
object ConnectDiagnosis {

    /** The host answered, but its Security settings forbid web clients. */
    const val CODE_WEB_CLIENT_DISABLED = "web_client_disabled"

    data class Result(
        val messageRes: Int,
        val statusCode: Int,
        val code: String?,
        val args: List<Any> = emptyList(),
    )

    /**
     * @param statusCode HTTP status from the WebView or the follow-up probe,
     *   or 0 when no response was ever produced.
     * @param body response body (the caller reads only a few KiB), or null.
     * @param error exception the probe hit, or null.
     * @return null when this is not a failure the shell knows how to explain.
     */
    fun diagnose(statusCode: Int, body: String?, error: Throwable?): Result? {
        if (error != null) {
            when (classify(error)) {
                Kind.SSL -> return Result(R.string.web_https_required, statusCode, null)
                Kind.CONNECT -> return Result(R.string.web_connect_failed, statusCode, null)
                null -> Unit
            }
        }
        if (statusCode !in 400..599) return null

        val code = parseCode(body)
        if (code == CODE_WEB_CLIENT_DISABLED) {
            return Result(R.string.web_client_disabled, statusCode, code)
        }

        // Everything else is shown with the status (and the host's own code,
        // when there is one) so the report can be matched against the core.
        return if (code.isNullOrEmpty()) {
            Result(R.string.web_http_error, statusCode, null, listOf(statusCode))
        } else {
            Result(R.string.web_http_error_code, statusCode, code, listOf(statusCode, code))
        }
    }

    private enum class Kind { SSL, CONNECT }

    private fun classify(error: Throwable): Kind? {
        // A TLS failure is often wrapped in an IOException/SocketException,
        // so inspect the whole chain. SSL wins over a connect failure: when
        // the handshake dies, "check remote access and firewall" is the wrong
        // advice even though the outer exception is socket-shaped.
        val chain = generateSequence(error) { it.cause }.take(8).toList()
        if (chain.any { it is SSLException }) return Kind.SSL
        if (chain.any {
                it is ConnectException ||
                    it is UnknownHostException ||
                    it is NoRouteToHostException
            }
        ) {
            return Kind.CONNECT
        }
        return null
    }

    /**
     * Extracts the string `code` field from the host's small JSON error body
     * (`{"type":"error","code":"...","message":"..."}`).
     *
     * This is a scanner rather than `org.json.JSONObject` on purpose: the
     * Android `org.json` methods are stubs in local JVM tests, and keeping the
     * parser here is what lets [diagnose] stay unit-tested. It only needs to
     * understand one top-level string field; malformed bodies return null and
     * the caller falls back to the HTTP status.
     */
    fun parseCode(body: String?): String? {
        val text = body ?: return null
        val key = "\"code\""
        var index = text.indexOf(key)
        while (index >= 0) {
            var cursor = index + key.length
            while (cursor < text.length && text[cursor].isWhitespace()) cursor++
            if (cursor < text.length && text[cursor] == ':') {
                cursor++
                while (cursor < text.length && text[cursor].isWhitespace()) cursor++
                if (cursor < text.length && text[cursor] == '"') {
                    val value = readJsonString(text, cursor)
                    if (value != null) {
                        return value.trim().takeIf { it.isNotEmpty() }
                    }
                }
            }
            index = text.indexOf(key, index + key.length)
        }
        return null
    }

    /** Reads a JSON string starting at [start] (the opening quote). */
    private fun readJsonString(text: String, start: Int): String? {
        val out = StringBuilder()
        var index = start + 1
        while (index < text.length) {
            when (val c = text[index]) {
                '"' -> return out.toString()
                '\\' -> {
                    if (index + 1 >= text.length) return null
                    when (val escaped = text[index + 1]) {
                        '"', '\\', '/' -> out.append(escaped)
                        'b' -> out.append('\b')
                        'f' -> out.append('\u000C')
                        'n' -> out.append('\n')
                        'r' -> out.append('\r')
                        't' -> out.append('\t')
                        'u' -> {
                            if (index + 5 >= text.length) return null
                            val code = text.substring(index + 2, index + 6)
                                .toIntOrNull(16) ?: return null
                            out.append(code.toChar())
                            index += 4
                        }
                        else -> return null
                    }
                    index += 2
                }
                else -> {
                    out.append(c)
                    index++
                }
            }
        }
        return null
    }
}
