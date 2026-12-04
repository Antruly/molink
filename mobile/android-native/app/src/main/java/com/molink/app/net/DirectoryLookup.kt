package com.molink.app.net

import android.util.Log
import java.io.IOException
import java.util.concurrent.ConcurrentHashMap
import java.util.concurrent.TimeUnit
import javax.net.ssl.SSLException
import okhttp3.OkHttpClient
import okhttp3.Request
import org.json.JSONObject

/// The answer to "what address is this device ID at today".
sealed interface DirectoryResult {
    /// The directory knows the device and saw it recently.
    data class Found(val host: String, val port: Int, val version: String = "") : DirectoryResult

    /// The lookup itself failed; `message` is what the user sees instead of a
    /// half-explained protocol error. `retryable` distinguishes a transient
    /// problem (network, server busy) from a definite answer such as an
    /// offline device, so the session only spends its reconnect budget on
    /// the former.
    data class Failed(val message: String, val retryable: Boolean = false) : DirectoryResult
}

/// Resolves a device ID through the public directory endpoint the server
/// offers for clients without directory credentials. The relation is
/// address-only: the directory never carries media and the phone still opens
/// the normal `/ws/session` socket with its own credentials.
///
/// The URL is the built-in directory unless the user overrides it in
/// settings. TLS to the built-in server is signed by a private CA, so a
/// network security config adds that CA as a trust anchor for this host only
/// (`res/xml/network_security_config.xml`); the default system anchors keep
/// working for a self-hosted HTTPS directory behind a public certificate.
class DirectoryLookup(
    private val baseUrl: () -> String,
    private val clock: () -> Long = { System.currentTimeMillis() },
) {
    private val client = OkHttpClient.Builder()
        .connectTimeout(6, TimeUnit.SECONDS)
        .readTimeout(8, TimeUnit.SECONDS)
        .callTimeout(10, TimeUnit.SECONDS)
        .build()

    /// A reconnect loop asks for the same ID again within seconds. The
    /// public endpoint allows twenty lookups per minute per source address,
    /// so a short-lived answer is reused instead of spending that budget and
    /// tripping the limiter during a retry storm.
    private class Entry(val result: DirectoryResult.Found, val at: Long)

    private val recent = ConcurrentHashMap<String, Entry>()

    suspend fun resolve(id: String): DirectoryResult {
        val cached = recent[id]
        if (cached != null && clock() - cached.at < CACHE_TTL_MS) return cached.result
        // An empty setting means the built-in directory: that is what the
        // settings page promises and what the desktop core registers with.
        val server = baseUrl().trim().trimEnd('/').ifEmpty { DEFAULT_URL }
        val request = runCatching {
            Request.Builder()
                .url("$server/v1/devices/public?id=$id")
                .header("Accept", "application/json")
                .build()
        }.getOrElse {
            Log.w(TAG, "directory url rejected: ${it.message}")
            return DirectoryResult.Failed("设置里的 ID 服务器地址不正确，请写成 http:// 或 https:// 开头。")
        }
        val response = try {
            client.newCall(request).execute()
        } catch (ssl: SSLException) {
            Log.w(TAG, "directory lookup TLS failed: ${ssl.message}")
            return DirectoryResult.Failed(
                "ID 服务器的证书不受信任。若使用自建服务器，请换成受信任的证书或 http:// 地址。",
                retryable = false,
            )
        } catch (io: IOException) {
            Log.w(TAG, "directory lookup failed: ${io.javaClass.simpleName}: ${io.message}")
            return DirectoryResult.Failed(
                "连不上 ID 服务器，请检查网络，或确认设置里的服务器地址。",
                retryable = true,
            )
        }
        val result = response.use { reply ->
            parseReply(reply.code, reply.body?.string().orEmpty())
        }
        if (result is DirectoryResult.Found) recent[id] = Entry(result, clock())
        return result
    }

    companion object {
        /// The directory the desktop core registers with when no custom server
        /// is configured (`MOLINK_DEFAULT_SERVER_URL`).
        const val DEFAULT_URL = "https://molink.ssvr.top:28430"
        private const val CACHE_TTL_MS = 45_000L
        private const val TAG = "MolinkDirectory"

        /// Map one HTTP answer onto a user-facing result. Pure so the mapping
        /// is covered on the JVM; the transport above only adds exceptions.
        fun parseReply(status: Int, body: String): DirectoryResult =
            when (status) {
                200 -> {
                    val json = runCatching { JSONObject(body) }.getOrNull()
                    val host = json?.optString("host").orEmpty().trim()
                    val port = json?.optInt("port", 0) ?: 0
                    if (json == null || json.optString("type") != "device") {
                        DirectoryResult.Failed("ID 服务器返回的内容无法识别，请稍后再试。")
                    } else if (host.isEmpty() || port !in 1..65535) {
                        DirectoryResult.Failed("ID 服务器没有给出这台设备的地址，请确认主机在线后重试。")
                    } else {
                        DirectoryResult.Found(host, port, json.optString("version"))
                    }
                }
                404 -> DirectoryResult.Failed(
                    "找不到这个设备 ID，或设备当前不在线。请确认主机已开机并连上 ID 服务器；" +
                        "如果输入的是主机名，请带上端口，例如 myhost:28418。",
                )
                400 -> DirectoryResult.Failed("设备 ID 格式不正确，请检查后再试。")
                429 -> DirectoryResult.Failed("ID 服务器查询太频繁，请等几秒再试。", retryable = true)
                503 -> DirectoryResult.Failed("ID 服务器暂时不可用，请稍后再试。", retryable = true)
                else -> DirectoryResult.Failed("ID 服务器返回了错误（HTTP $status），请稍后再试。", retryable = true)
            }
    }
}
