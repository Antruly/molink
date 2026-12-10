package com.molink.app.net

/// What a scanned connection code says.
///
/// The desktop shows the code on its home page; the phone points its camera at
/// it instead of typing an ID, an address, a port and (later) a code. The
/// payload is a small URI so the host can carry everything it knows:
///
///     molink://connect?id=HAESUPXRM&host=192.168.2.112&port=28418&name=DESK
///
/// A plain nine-character ID or a bare `192.168.1.10:28418` is accepted too, so
/// a QR that was made by hand still works. Anything else is refused instead of
/// being passed on as a hostname: a phone that silently dials the URL of a
/// random website would look broken.
///
/// The verification code is deliberately *not* part of the payload: a QR is a
/// picture that can be photographed and kept, and the code is the one secret
/// the host shows for a reason.
data class ScanTarget(
    /// Nine-character directory ID, compact (no dashes).
    val id: String? = null,
    /// Address as the host sees itself on its LAN.
    val host: String? = null,
    val port: Int? = null,
    /// The host's computer name, for the confirm card and the recent list.
    val name: String? = null,
) {
    /// `192.168.2.112:28418`, when the code carried an address.
    fun lanEndpoint(): String? {
        val address = host ?: return null
        val resolved = port ?: ScanPayload.DEFAULT_PORT
        return if (address.contains(':') && !address.startsWith("[")) {
            "[$address]:$resolved"
        } else {
            "$address:$resolved"
        }
    }

    /// The string the home page's address field would take.
    ///
    /// A private address is used directly: the phone that just scanned the
    /// host's own screen is almost always on the same network, and this path
    /// needs neither the directory nor the internet. Any other address falls
    /// back to the directory ID when the code carried one, because a public
    /// address in a QR is usually a router's WAN address that may have moved.
    fun address(): String? {
        val lan = lanEndpoint()
        val direct = lan != null && (id == null || ScanPayload.isLocal(host.orEmpty()))
        return when {
            direct -> lan
            id != null -> DeviceId.display(id)
            else -> lan
        }
    }

    /// The card label: the host's name when it sent one, else what it dials.
    fun label(): String = name?.takeIf { it.isNotBlank() } ?: address().orEmpty()
}

object ScanPayload {
    /// The core's default TCP port, also the one a bare address means.
    const val DEFAULT_PORT = 28418

    private const val URI_PREFIX = "molink:"

    /// Parse a decoded QR text. Null means "not a moLink code".
    fun parse(raw: String): ScanTarget? {
        val text = raw.trim().replace("\r", "").replace("\n", " ")
        if (text.isEmpty() || text.length > 512) return null
        if (text.startsWith(URI_PREFIX, ignoreCase = true)) return parseUri(text)
        // Any other scheme is a link (a website, a Wi-Fi label), not a host.
        if (text.contains("://")) return null
        // A hand-made code: a nine-character ID, or an address with an
        // optional port.
        val id = if (DeviceId.looksLikeId(text)) DeviceId.normalize(text) else null
        if (id != null) return ScanTarget(id = id, port = null)
        val parsed = MolinkAddress.parse(text) ?: return null
        return ScanTarget(host = parsed.first, port = parsed.second)
    }

    private fun parseUri(raw: String): ScanTarget? {
        val afterScheme = raw.substringAfter(':', "").removePrefix("//").trim()
        if (afterScheme.isEmpty()) return null
        val path = afterScheme.substringBefore('?').trim().trim('/')
        val params = parseQuery(afterScheme.substringAfter('?', ""))
        val id = (params["id"] ?: params["device"] ?: path.takeIf { DeviceId.looksLikeId(it) })
            ?.let { DeviceId.normalize(it) }
        val hostRaw = params["host"] ?: params["addr"] ?: params["address"]
        val portRaw = params["port"]?.toIntOrNull()
        val endpoint = hostRaw?.let { host ->
            when {
                host.isBlank() -> null
                portRaw != null -> "$host:$portRaw"
                else -> host
            }
        }?.let { MolinkAddress.parse(it) }
        if (id == null && endpoint == null) return null
        return ScanTarget(
            id = id,
            host = endpoint?.first,
            port = endpoint?.second ?: params["port"]?.toIntOrNull(),
            name = params["name"]?.trim()?.take(64)?.ifBlank { null },
        )
    }

    private fun parseQuery(query: String): Map<String, String> {
        if (query.isBlank()) return emptyMap()
        val values = LinkedHashMap<String, String>()
        query.split('&').forEach { pair ->
            if (pair.isBlank()) return@forEach
            val key = decode(pair.substringBefore('=')).lowercase()
            val value = decode(pair.substringAfter('=', ""))
            if (key.isNotEmpty() && value.isNotEmpty()) values[key] = value
        }
        return values
    }

    private fun decode(value: String): String = try {
        java.net.URLDecoder.decode(value, "UTF-8")
    } catch (_: Exception) {
        value
    }

    /// Whether an address is one the phone would reach without leaving the
    /// network it is on: RFC 1918, link-local, loopback, or a dotless hostname.
    /// A dotless name is an mDNS/hosts entry, not something on the internet.
    fun isLocal(host: String): Boolean {
        val value = host.trim().lowercase()
        if (value.isEmpty()) return false
        if (value == "localhost" || value == "::1") return true
        if (value.contains(':')) return false
        val parts = value.split('.')
        if (parts.size == 4 && parts.all { part -> part.toIntOrNull() in 0..255 }) {
            val a = parts[0].toInt()
            val b = parts[1].toInt()
            return a == 127 || a == 10 ||
                (a == 192 && b == 168) ||
                (a == 172 && b in 16..31) ||
                (a == 169 && b == 254)
        }
        // A name without a dot is an mDNS/hosts entry, and the names people
        // give their own machines stay on the LAN too.
        val suffix = value.substringAfterLast('.', "")
        return !value.contains('.') || suffix in setOf("local", "lan", "home", "internal")
    }
}
