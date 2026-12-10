package com.molink.app.net

/// Why a host turned a phone away before the session even started.
///
/// A remote `/api/device` has three different outcomes on a healthy build:
/// `403 remote_access_disabled` (the LAN switch is off), `401 unauthorized`
/// (the switch is on and this phone must type a code), and nothing at all --
/// the access hook drops a non-local TCP connection before parsing HTTP when
/// LAN access is off, which OkHttp reports as "unexpected end of stream".
/// The last two look alike but only the `401` is fixed by a code, so the
/// classes are kept apart here and get different copy.
object HostRefusal {
    /// The `code` field of the host's JSON refusal (backend `remote_access_disabled`).
    const val ACCESS_DISABLED = "remote_access_disabled"

    fun isAccessDisabled(reason: String): Boolean = reason.contains(ACCESS_DISABLED)

    /// The host accepted the TCP connection and closed it without an HTTP
    /// answer, i.e. its access hook refused this machine rather than its
    /// credentials. Retrying or typing a code reaches the same closed door.
    fun isClosedByHost(reason: String): Boolean {
        val text = reason.lowercase()
        return text.contains("unexpected end of stream") ||
            text.contains("connection reset") ||
            text.contains("broken pipe")
    }

    /// The host is online but serves only its own machine.
    fun accessDisabledCopy(): String =
        "主机没有允许局域网访问。请在主机上打开「偏好设置 → 安全 → 允许局域网/IP 访问」，再点重试。"

    /// The host closed the connection before answering, so it is up but will
    /// not receive this phone. The switch is the usual cause and the only one
    /// a phone user can act on.
    fun refusedCopy(): String =
        "主机拒绝了本机的连接。请在主机上确认「偏好设置 → 安全 → 允许局域网/IP 访问」已打开" +
            "（该主机也可能只允许本机使用），然后点重试。"

    /// Nothing answered at all: offline, wrong address, or a host that keeps
    /// its door shut behind a firewall. The LAN switch is the part a phone
    /// user usually misses.
    fun unreachableCopy(): String =
        "连接不上该主机。请确认主机在线、地址填写正确；若主机在另一台电脑上，" +
            "还要在主机「偏好设置 → 安全」里打开「允许局域网/IP 访问」。"
}
