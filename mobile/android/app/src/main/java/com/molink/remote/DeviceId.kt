package com.molink.remote

/**
 * Recognises the device ID printed on a moLink host (`GHQE8K9SG`).
 *
 * The setup screen accepts both a real address and an ID in the same field,
 * so this has to be strict: anything with a `.` or `:` is an address (or a
 * URL), and a bare word such as `myhost` must stay a hostname instead of
 * being sent to the directory as an ID.
 *
 * Deliberately plain Kotlin so the rule runs as a JVM unit test.
 */
object DeviceId {

    const val MIN_LENGTH = 6
    const val MAX_LENGTH = 24

    /** True when [raw] should be resolved through the directory server. */
    fun looksLikeId(raw: String): Boolean {
        val id = raw.trim()
        if (id.length !in MIN_LENGTH..MAX_LENGTH) return false
        // An address always carries a dot (IPv4/hostname) or a colon (port or
        // IPv6); an ID never does.
        if (id.any { it == '.' || it == ':' }) return false
        if (id.any { !(it.isAsciiLetter() || it.isAsciiDigit() || it == '-') }) return false
        // Real IDs mix letters and digits (`GHQE8K9SG`, `8T4-796-PDK`).
        // Keeping a plain word (`myhost`) a hostname avoids sending every
        // short LAN name to the public directory.
        return id.any { it.isAsciiDigit() } && id.any { it.isAsciiLetter() }
    }

    private fun Char.isAsciiLetter(): Boolean = this in 'A'..'Z' || this in 'a'..'z'

    private fun Char.isAsciiDigit(): Boolean = this in '0'..'9'
}
