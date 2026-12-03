package com.molink.app.net

/// One chord from the session key strip: the modifiers held around a single
/// tapped key. The protocol injects modifiers and the key separately, so the
/// order of these events is the chord: modifiers down in the order the user
/// latched them, the key down/up, then the modifiers released in reverse.
/// Releasing in mirror order is what every desktop injector expects (the
/// innermost modifier lets go first), and it keeps a failed key-up from
/// leaving a modifier stuck on the host.
fun chordEvents(modifiers: List<String>, code: String): List<Pair<String, Boolean>> {
    val presses = modifiers.filter { it.isNotEmpty() }
    return presses.map { it to true } +
        (code to true) +
        (code to false) +
        presses.asReversed().map { it to false }
}

/// A single key with no modifiers is still a chord: the same two events the
/// IME's special keys send, so the strip and the hardware path stay one shape.
fun tapEvents(code: String): List<Pair<String, Boolean>> = chordEvents(emptyList(), code)
