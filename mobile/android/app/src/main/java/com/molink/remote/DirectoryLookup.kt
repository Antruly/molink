package com.molink.remote

import java.io.IOException
import java.net.HttpURLConnection
import java.net.SocketTimeoutException
import java.net.URL

/**
 * Resolves a device ID (the code shown on a moLink host) to its current
 * `host:port` through the directory server's public lookup:
 *
 *     GET <directory>/v1/devices/public?id=<ID>
 *
 * A successful response is `{"id":"...","online":true,"host":"203.0.113.7",
 * "port":28418,"version":"0.12.49"}`. The result is cached for
 * [CACHE_TTL_MS] so pressing Connect twice does not hit the directory twice.
 *
 * Network failures and timeouts are retried once, after [RETRY_DELAY_MS];
 * 404/429 are definite answers and are not retried. Plain Kotlin with
 * `HttpURLConnection`, which also lets the JVM tests point it at a local
 * socket server.
 */
class DirectoryLookup(
    directory: String = DEFAULT_DIRECTORY,
    private val connectTimeoutMillis: Int = TIMEOUT_MS,
    private val readTimeoutMillis: Int = TIMEOUT_MS,
    private val retryDelayMillis: Long = RETRY_DELAY_MS,
    private val cacheTtlMillis: Long = CACHE_TTL_MS,
    private val clock: () -> Long = { System.currentTimeMillis() },
) {

    sealed class Result {
        data class Found(val host: String, val port: Int) : Result()

        /** 404: the ID is unknown, or the device has not checked in. */
        object Offline : Result()

        /** 429: the directory rate-limited this caller. */
        object RateLimited : Result()

        /**
         * The lookup could not be completed (network, timeout, or a response
         * the directory did not produce). [detail] is shown in parentheses.
         */
        data class Failed(
            val detail: String,
            val retryable: Boolean = false,
        ) : Result()
    }

    private data class Cached(val host: String, val port: Int, val expiresAt: Long)

    /** [DEFAULT_DIRECTORY] without trailing slashes, ready for concatenation. */
    private val baseUrl = directory.trim().trimEnd('/')

    private val cache = HashMap<String, Cached>()

    fun lookup(id: String): Result {
        val key = id.trim()
        if (key.isEmpty()) return Result.Offline

        synchronized(cache) {
            val cached = cache[key]
            if (cached != null) {
                if (clock() < cached.expiresAt) {
                    return Result.Found(cached.host, cached.port)
                }
                cache.remove(key)
            }
        }

        var result = attempt(key)
        val firstFailure = result as? Result.Failed
        if (firstFailure != null && firstFailure.retryable) {
            if (!sleepBeforeRetry()) return firstFailure
            result = attempt(key)
        }
        if (result is Result.Found) {
            synchronized(cache) {
                cache[key] = Cached(result.host, result.port, clock() + cacheTtlMillis)
            }
        }
        return result
    }

    /** Resource for the error text; [Result.Found] has no message. */
    fun messageRes(result: Result): Int = when (result) {
        is Result.Found -> 0
        Result.Offline -> R.string.directory_offline
        Result.RateLimited -> R.string.directory_rate_limited
        is Result.Failed -> R.string.directory_unavailable
    }

    private fun attempt(id: String): Result {
        var connection: HttpURLConnection? = null
        return try {
            val url = URL("$baseUrl/v1/devices/public?id=${HostTarget.encode(id)}")
            connection = (url.openConnection() as HttpURLConnection).apply {
                requestMethod = "GET"
                connectTimeout = connectTimeoutMillis
                readTimeout = readTimeoutMillis
                useCaches = false
                setRequestProperty("Accept", "application/json")
            }
            when (val status = connection.responseCode) {
                200 -> parse(connection.inputStream.use { readAll(it) })
                404 -> Result.Offline
                429 -> Result.RateLimited
                else -> Result.Failed("HTTP $status")
            }
        } catch (_: SocketTimeoutException) {
            Result.Failed(TIMEOUT_DETAIL, retryable = true)
        } catch (error: IOException) {
            Result.Failed(
                error.message?.takeIf { it.isNotBlank() } ?: error.javaClass.simpleName,
                retryable = true,
            )
        } finally {
            connection?.disconnect()
        }
    }

    /**
     * Reads the small JSON body. The Android `org.json` classes are stubs in
     * local JVM tests, so the two fields this needs are scanned directly, the
     * same way [ConnectDiagnosis] handles the host's error bodies.
     */
    private fun parse(body: String): Result {
        val host = jsonString(body, "host")
            ?: jsonString(body, "address")
            ?: jsonString(body, "peer_ip")
        val port = jsonInt(body, "port")
        if (host.isNullOrBlank() || port == null || port !in 1..65535) {
            return Result.Failed("invalid response")
        }
        return Result.Found(host.trim(), port)
    }

    private fun jsonString(text: String, key: String): String? {
        val marker = "\"$key\""
        var index = text.indexOf(marker)
        while (index >= 0) {
            var cursor = skipSpace(text, index + marker.length)
            if (cursor < text.length && text[cursor] == ':') {
                cursor = skipSpace(text, cursor + 1)
                if (cursor < text.length && text[cursor] == '"') {
                    readJsonString(text, cursor)?.let { return it }
                }
            }
            index = text.indexOf(marker, index + marker.length)
        }
        return null
    }

    private fun jsonInt(text: String, key: String): Int? {
        val marker = "\"$key\""
        var index = text.indexOf(marker)
        while (index >= 0) {
            var cursor = skipSpace(text, index + marker.length)
            if (cursor < text.length && text[cursor] == ':') {
                cursor = skipSpace(text, cursor + 1)
                val end = cursor
                while (cursor < text.length && text[cursor] in '0'..'9') cursor++
                if (cursor > end) return text.substring(end, cursor).toIntOrNull()
            }
            index = text.indexOf(marker, index + marker.length)
        }
        return null
    }

    private fun skipSpace(text: String, from: Int): Int {
        var index = from
        while (index < text.length && text[index].isWhitespace()) index++
        return index
    }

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

    private fun readAll(stream: java.io.InputStream): String {
        val buffer = ByteArray(4096)
        val out = java.io.ByteArrayOutputStream()
        while (true) {
            val read = stream.read(buffer)
            if (read < 0) break
            out.write(buffer, 0, read)
            // A directory answer is tiny; refuse to buffer an endless stream.
            if (out.size() > MAX_BODY_BYTES) break
        }
        return out.toString(Charsets.UTF_8.name())
    }

    private fun sleepBeforeRetry(): Boolean = try {
        if (retryDelayMillis > 0) Thread.sleep(retryDelayMillis)
        true
    } catch (_: InterruptedException) {
        Thread.currentThread().interrupt()
        false
    }

    companion object {
        // The directory listens on 28430, not 443: without the port every
        // lookup talks to a closed port and the app reports a timeout.
        const val DEFAULT_DIRECTORY = "https://molink.ssvr.top:28430"

        /** Connect/read timeout for one lookup attempt. */
        const val TIMEOUT_MS = 8_000

        /** Wait between the first attempt and the single retry. */
        const val RETRY_DELAY_MS = 500L

        /** How long a resolved address is reused. */
        const val CACHE_TTL_MS = 60_000L

        private const val MAX_BODY_BYTES = 64 * 1024
        private const val TIMEOUT_DETAIL = "timeout"
    }
}
