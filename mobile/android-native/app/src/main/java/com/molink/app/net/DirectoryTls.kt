package com.molink.app.net

import java.net.URI
import java.security.SecureRandom
import java.security.cert.X509Certificate
import javax.net.ssl.SSLContext
import javax.net.ssl.SSLSocketFactory
import javax.net.ssl.TrustManager
import javax.net.ssl.X509TrustManager

/// Certificate policy for the ID directory.
///
/// The built-in directory always validates its chain: its certificate comes
/// from Cloudflare's Origin CA and is pinned as a trust anchor in
/// `res/xml/network_security_config.xml`. A self-hosted directory often speaks
/// HTTPS with a self-signed certificate, which Android refuses by default;
/// the settings page therefore offers one explicit switch. The switch is
/// honoured for that user's own HTTPS server only -- never for the built-in
/// directory, and never for plain HTTP (which has no certificate to check).
object DirectoryTls {
    /// The directory a device dials when no custom server is configured
    /// (`DirectoryLookup.DEFAULT_URL`). Kept here as a host so the rule does
    /// not repeat URL spelling.
    const val BUILT_IN_HOST = "molink.ssvr.top"

    /// True only when the user turned the switch on *and* the target is a
    /// custom HTTPS directory. Anything malformed falls back to strict
    /// validation rather than silently trusting.
    fun relaxedAllowed(serverUrl: String, trusted: Boolean): Boolean {
        if (!trusted) return false
        val uri = runCatching { URI(serverUrl.trim()) }.getOrNull() ?: return false
        if (!uri.scheme.equals("https", ignoreCase = true)) return false
        val host = uri.host?.lowercase()?.trimEnd('.') ?: return false
        return host.isNotEmpty() && host != BUILT_IN_HOST
    }
}

/// TLS plumbing behind the switch: accepts any server certificate and any
/// hostname. Scoped narrowly on purpose -- [DirectoryTls.relaxedAllowed]
/// decides who may use it, and nothing else in the app does.
internal object RelaxedTls {
    val trustManager: X509TrustManager = object : X509TrustManager {
        override fun checkClientTrusted(chain: Array<out X509Certificate>?, authType: String?) {}
        override fun checkServerTrusted(chain: Array<out X509Certificate>?, authType: String?) {}
        override fun getAcceptedIssuers(): Array<X509Certificate> = emptyArray()
    }

    val socketFactory: SSLSocketFactory by lazy {
        SSLContext.getInstance("TLS").apply {
            init(null, arrayOf<TrustManager>(trustManager), SecureRandom())
        }.socketFactory
    }
}
