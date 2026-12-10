package com.molink.app.net

/// The six-digit second factor (RFC 6238) a host asks for after the
/// verification code has been accepted. Kept as a pure function so the input
/// rules are testable without a host: a phone keyboard, a pasted authenticator
/// code and a scan-to-clipboard copy all end up in one shape.
///
/// Authenticator apps show "123 456" and people paste it whole, so spaces,
/// hyphens and any other separator are dropped; only the first six digits are
/// kept, because the host accepts exactly six and a longer paste is a typo,
/// not a longer code.
object TotpCode {
    const val DIGITS = 6

    fun normalize(raw: String): String = raw.filter { it.isDigit() }.take(DIGITS)

    /// True when the input already carries a complete six-digit code. The
    /// dialog uses it to keep the submit button honest instead of sending a
    /// half-typed number and burning a failed-attempt slot on the host.
    fun ready(raw: String): Boolean = normalize(raw).length == DIGITS
}
