package com.molink.app.ui

/**
 * What the system back gesture acts on while a session page is on screen.
 *
 * The picture is not a page the user navigates into: it is the session. So
 * back first closes whatever page is drawn on top of it, in stacking order,
 * and only then puts the session away. Without that order a user reading the
 * file browser or 画面 was dropped on the home page (with the panel gone and
 * the folder forgotten) by the same gesture that should have closed the panel.
 */
enum class SessionBackTarget {
    Info,
    Sessions,
    Files,
    Quality,
    Clipboard,
    KeyStrip,
    Leave,
}

/**
 * Decide the target from the open flags. The detail page is drawn last inside
 * 画面, so it wins over the panel that opened it; the session switcher can be
 * opened over any of those and therefore closes next; the three full-screen
 * panels are mutually exclusive in practice, and their order is only a
 * fallback. The key strip is a strip, not a page, but closing it is what its ✕
 * does and it releases latched modifiers, so back takes it before leaving.
 */
fun sessionBackTarget(
    infoOpen: Boolean,
    sessionsOpen: Boolean,
    filesOpen: Boolean,
    qualityOpen: Boolean,
    clipboardOpen: Boolean,
    keysOpen: Boolean,
): SessionBackTarget = when {
    infoOpen -> SessionBackTarget.Info
    sessionsOpen -> SessionBackTarget.Sessions
    filesOpen -> SessionBackTarget.Files
    qualityOpen -> SessionBackTarget.Quality
    clipboardOpen -> SessionBackTarget.Clipboard
    keysOpen -> SessionBackTarget.KeyStrip
    else -> SessionBackTarget.Leave
}
