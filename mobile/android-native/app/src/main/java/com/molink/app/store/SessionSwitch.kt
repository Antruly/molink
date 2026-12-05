package com.molink.app.store

/// A host label split for the session toolbar: the port is the only part of
/// `10.0.2.2:40731` that tells two sessions apart, so it must never be the part
/// an ellipsis eats. The head ellipsizes, the port is drawn after it.
data class HostLabelParts(val head: String, val port: String?)

/// Split `host:port` at the last colon when the tail is digits. Anything else
/// (a name, an IPv6 without brackets, an ID) is left whole, so the toolbar shows
/// it exactly as the user saved it.
fun splitHostLabel(label: String): HostLabelParts {
    val trimmed = label.trim()
    val colon = trimmed.lastIndexOf(':')
    if (colon <= 0) return HostLabelParts(trimmed, null)
    val port = trimmed.substring(colon + 1)
    if (port.isEmpty() || port.any { it !in '0'..'9' }) return HostLabelParts(trimmed, null)
    return HostLabelParts(trimmed.substring(0, colon), ":$port")
}

/// One row of the in-session session switcher. The row's title falls back to
/// the address when the user never renamed the host, so the secondary line --
/// the address -- would repeat the title word for word and steal the width the
/// status line needs. Return it only when it says something new.
fun switchRowAddress(label: String, address: String): String? {
    val title = label.trim().ifBlank { address }
    return address.takeIf { it.isNotBlank() && it != title }
}
