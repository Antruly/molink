package com.molink.remote

/** A validated `host:port` target for one remote moLink core. */
data class HostTarget(val host: String, val port: Int) {

    /** Host with the brackets IPv6 needs in a URL authority. */
    val authority: String
        get() = if (host.contains(':')) "[$host]:$port" else "$host:$port"

    /**
     * URL of the host's own Web UI, opened directly on the session.
     *
     * The plain root (`/`) is the home screen: it first asks for the host's
     * verification code, then makes the user type the same address and code
     * again before a session exists. The popout entry point is what the
     * desktop shell uses for a session window (frontend `App.tsx` and
     * `windows.ts`): it takes `host`/`port`/`token`, skips the local UI and
     * creates the session immediately.
     *
     * `token` is the host's verification code. It travels in the query, just
     * like the desktop popout, and is consumed by the host's session handshake;
     * it is never stored by the app.
     *
     * The per-launch `client` token is only needed when the host gates its
     * loopback UI (`allow_web_client` off). A phone is not a loopback peer, so
     * it cannot obtain that token from `/api/device` (loopback-only) and does
     * not need it; the argument exists for the same-machine/adb case.
     */
    fun sessionUrl(clientToken: String?, code: String): String {
        val params = mutableListOf(
            "popout=1",
            "host=${encode(host)}",
            "port=$port",
            "token=${encode(code.trim())}",
            "intent=desktop",
            // The page's mobile controls (touch text input and its own dock)
            // are what the shell's keyboard button and gestures assume.
            "touch=1",
        )
        clientToken?.trim()?.takeIf { it.isNotEmpty() }?.let {
            params.add("client=${encode(it)}")
        }
        return "http://$authority/?${params.joinToString("&")}"
    }

    companion object {
        const val DEFAULT_PORT = 28418

        /**
         * Accepts `host`, `host:port`, `[v6]:port` and a full URL; the path,
         * query and fragment are discarded. Returns null when the text cannot
         * be a host at all, or the port is out of range.
         */
        fun parse(raw: String): HostTarget? {
            var value = raw.trim()
            if (value.isEmpty()) return null
            val scheme = value.indexOf("://")
            if (scheme >= 0) value = value.substring(scheme + 3)
            value = value.substringBefore('/')
                .substringBefore('?')
                .substringBefore('#')
            if (value.isEmpty()) return null

            val hostPart: String
            var portPart = ""
            if (value.startsWith("[")) {
                val close = value.indexOf(']')
                if (close < 0) return null
                hostPart = value.substring(1, close)
                val rest = value.substring(close + 1)
                if (rest.startsWith(":")) {
                    portPart = rest.substring(1)
                } else if (rest.isNotEmpty()) {
                    return null
                }
            } else {
                val colon = value.lastIndexOf(':')
                if (colon > 0 && value.indexOf(':') == colon) {
                    hostPart = value.substring(0, colon)
                    portPart = value.substring(colon + 1)
                } else {
                    // No port, or an unbracketed IPv6 literal.
                    hostPart = value
                }
            }

            if (hostPart.isEmpty() || hostPart.any { it.isWhitespace() }) return null
            val port = if (portPart.isEmpty()) {
                DEFAULT_PORT
            } else {
                portPart.toIntOrNull() ?: return null
            }
            if (port !in 1..65535) return null
            return HostTarget(hostPart, port)
        }

        /** True when the only problem is a non-numeric or out-of-range port. */
        fun hasInvalidPort(raw: String): Boolean {
            var value = raw.trim()
            val scheme = value.indexOf("://")
            if (scheme >= 0) value = value.substring(scheme + 3)
            value = value.substringBefore('/')
                .substringBefore('?')
                .substringBefore('#')
            if (value.isEmpty()) return false
            val portText = when {
                value.startsWith("[") ->
                    value.substringAfter(']', "").removePrefix(":")
                value.count { it == ':' } == 1 -> value.substringAfter(':')
                else -> return false
            }.trim()
            if (portText.isEmpty()) return false
            val port = portText.toIntOrNull() ?: return true
            return port !in 1..65535
        }

        /**
         * Percent-encodes one query-component value. Only RFC 3986 unreserved
         * characters survive; everything else is UTF-8 hex. Keeping this in
         * plain Kotlin (instead of `android.net.Uri`) is what lets the URL
         * builder run under the JVM unit tests.
         */
        fun encode(value: String): String {
            if (value.isEmpty()) return value
            val out = StringBuilder(value.length)
            for (byte in value.toByteArray(Charsets.UTF_8)) {
                val c = byte.toInt() and 0xff
                val unreserved = (c in 'A'.code..'Z'.code) ||
                    (c in 'a'.code..'z'.code) ||
                    (c in '0'.code..'9'.code) ||
                    c == '-'.code || c == '.'.code || c == '_'.code || c == '~'.code
                if (unreserved) {
                    out.append(c.toChar())
                } else {
                    out.append('%')
                    out.append(HEX[c shr 4])
                    out.append(HEX[c and 0x0f])
                }
            }
            return out.toString()
        }

        private const val HEX = "0123456789ABCDEF"
    }
}
