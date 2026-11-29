package com.molink.remote

/** One toolbar press: the latched modifiers, in canonical order, and the key. */
data class KeyPress(val modifiers: List<String>, val key: String)

/**
 * Translates the bottom toolbar into the page's `molinkKeys(modifiers, key)`
 * bridge. Pure Kotlin so the mapping (including "no modifier = plain key") is
 * a JVM test; the WebView call is just [callScript] evaluated by
 * [SessionView.sendKeyPress].
 */
object ModifierKeys {

    const val CTRL = "ctrl"
    const val ALT = "alt"
    const val SHIFT = "shift"
    const val WIN = "win"

    /** Modifiers always reach the page in this order, so it can press/release
     * them predictably. `win` is the JS `metaKey`; the page aliases it. */
    val ORDER: List<String> = listOf(CTRL, ALT, SHIFT, WIN)

    /** Shortcuts offered as buttons next to the modifier switches. */
    val COMBOS: List<KeyPress> = listOf(
        KeyPress(listOf(CTRL), "c"),
        KeyPress(listOf(CTRL), "v"),
        KeyPress(listOf(CTRL), "x"),
        KeyPress(listOf(CTRL), "z"),
        KeyPress(listOf(ALT), "Tab"),
        KeyPress(listOf(CTRL, SHIFT), "Escape"),
    )

    private val NAMED_LABELS = mapOf(
        "esc" to "Escape",
        "escape" to "Escape",
        "tab" to "Tab",
        "enter" to "Enter",
        "return" to "Enter",
        "backspace" to "Backspace",
        "bksp" to "Backspace",
        "⌫" to "Backspace",
        "del" to "Delete",
        "delete" to "Delete",
        "up" to "ArrowUp",
        "↑" to "ArrowUp",
        "down" to "ArrowDown",
        "↓" to "ArrowDown",
        "left" to "ArrowLeft",
        "←" to "ArrowLeft",
        "right" to "ArrowRight",
        "→" to "ArrowRight",
    )

    /** The latched switches, returned in [ORDER] regardless of toggle order. */
    fun modifiers(ctrl: Boolean, alt: Boolean, shift: Boolean, win: Boolean): List<String> {
        val selected = HashSet<String>(4)
        if (ctrl) selected.add(CTRL)
        if (alt) selected.add(ALT)
        if (shift) selected.add(SHIFT)
        if (win) selected.add(WIN)
        return ORDER.filter { it in selected }
    }

    /** A toolbar key label (`Esc`, `↑`, `c`, …) as the page's `key` value. */
    fun keyForLabel(label: String): String {
        val trimmed = label.trim()
        if (trimmed.isEmpty()) return ""
        return NAMED_LABELS[trimmed.lowercase()] ?: trimmed
    }

    /** One key tap with the currently latched modifiers. */
    fun press(
        ctrl: Boolean,
        alt: Boolean,
        shift: Boolean,
        win: Boolean,
        label: String,
    ): KeyPress = KeyPress(modifiers(ctrl, alt, shift, win), keyForLabel(label))

    /** What the toolbar shows for a latched modifier. */
    fun modifierLabel(modifier: String): String = when (modifier) {
        CTRL -> "Ctrl"
        ALT -> "Alt"
        SHIFT -> "Shift"
        WIN -> "Win"
        else -> modifier
    }

    /** `Ctrl+Shift+Esc`-style caption for a toolbar button. */
    fun displayLabel(press: KeyPress): String {
        val named = when (press.key) {
            "Escape" -> "Esc"
            "Backspace" -> "⌫"
            else -> press.key
        }
        // Shortcut captions use capitals: Ctrl+C, Ctrl+Z.
        val key = if (named.length == 1 && named[0].isLetter()) named.uppercase() else named
        return (press.modifiers.map { modifierLabel(it) } + key).joinToString("+")
    }

    /** The JavaScript the WebView evaluates for one press. */
    fun callScript(press: KeyPress): String = callScript(press.modifiers, press.key)

    fun callScript(modifiers: List<String>, key: String): String {
        val selected = modifiers.mapNotNull { normalizeModifier(it) }.toSet()
        val list = ORDER.filter { it in selected }
            .joinToString(separator = ",", prefix = "[", postfix = "]") { "\"$it\"" }
        return "window.molinkKeys && window.molinkKeys($list, ${jsString(key)})"
    }

    private fun normalizeModifier(value: String): String? = when (value.trim().lowercase()) {
        CTRL, "control" -> CTRL
        ALT -> ALT
        SHIFT -> SHIFT
        WIN, "meta", "super", "cmd", "command" -> WIN
        else -> null
    }

    /** A JS double-quoted string literal for a key label. */
    fun jsString(value: String): String {
        val out = StringBuilder(value.length + 2)
        out.append('"')
        for (ch in value) {
            when (ch) {
                '\\' -> out.append("\\\\")
                '"' -> out.append("\\\"")
                '\n' -> out.append("\\n")
                '\r' -> out.append("\\r")
                '\t' -> out.append("\\t")
                '\b' -> out.append("\\b")
                '\u000C' -> out.append("\\f")
                else -> if (ch < ' ') {
                    out.append(String.format("\\u%04x", ch.code))
                } else {
                    out.append(ch)
                }
            }
        }
        out.append('"')
        return out.toString()
    }
}
