package com.molink.app.net

/// Device IDs in the directory are nine characters from an alphabet that
/// leaves out the glyphs a person can confuse (I, L, O, 0, 1) and are shown
/// as `XXX-XXX-XXX`. The home page accepts either form: the dashes and any
/// spaces are separators, not data, and a lowercase paste is normalised.
///
/// Telling an ID apart from a hostname is the part that needs a rule. A
/// hostname is a name whose resolution the phone's DNS can do; an ID is only
/// meaningful to the directory. The web client calls anything without a dot,
/// a colon or a slash and with nine characters an ID -- which turns
/// `localhost` into an ID lookup. Here an ID must additionally be typed the
/// way the product shows it (uppercase, dashes, or with digits), and every
/// character must be inside the issued alphabet, so ordinary lowercase
/// hostnames keep going to DNS.
object DeviceId {
    private const val ALPHABET = "ABCDEFGHJKMNPQRSTUVWXYZ23456789"
    private const val LENGTH = 9

    /// Strip the separators people type and uppercase the rest. Returns the
    /// canonical nine characters, or null when the value cannot be an ID.
    fun normalize(raw: String): String? {
        val cleaned = buildString {
            raw.forEach { char ->
                when {
                    char == '-' || char == '_' || char.isWhitespace() -> Unit
                    char.isDigit() -> append(char)
                    char in 'a'..'z' -> append(char.uppercaseChar())
                    char in 'A'..'Z' -> append(char)
                    else -> return null
                }
            }
        }
        if (cleaned.length != LENGTH) return null
        if (cleaned.any { it !in ALPHABET }) return null
        return cleaned
    }

    /// Whether the input should be resolved through the directory instead of
    /// DNS. Addresses (dots, colons, slashes) never are; a plain lowercase
    /// hostname is left to the address parser.
    fun looksLikeId(raw: String): Boolean {
        val value = raw.trim()
        if (value.isEmpty()) return false
        if (value.any { it == '.' || it == ':' || it == '/' }) return false
        val marked = value.any { it == '-' || it == '_' || it.isUpperCase() || it.isDigit() }
        if (!marked) return false
        return normalize(value) != null
    }

    /// The grouped form the host screen shows, e.g. `F2W-KSE-44Y`.
    fun display(id: String): String =
        if (id.length == LENGTH) "${id.take(3)}-${id.substring(3, 6)}-${id.substring(6)}" else id
}
