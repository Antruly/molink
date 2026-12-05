package com.molink.app.net

import android.view.KeyEvent

/// Physical keyboard support for the session page.
///
/// The host injects by *position*, not by character: `backend/src/input/keymap.cpp`
/// turns each DOM `KeyboardEvent.code` into a Windows scan code, an X11 key
/// code or a Carbon key code, and the host's own layout decides the character.
/// So the phone only has to name the same physical key and send the modifiers
/// it is really holding -- exactly the batch the key strip builds -- instead of
/// shipping `text`. That way Ctrl+C, Alt+Tab and a non-US layout all behave the
/// way they do on the remote machine.
///
/// Keys the phone must keep for itself return null: Back closes the panels and
/// the session (see `ui/SessionBack`), and volume/power/media keys belong to
/// the device, not to the remote desktop.
object HardwareKeys {
    /// `KeyboardEvent.code` for a hardware key, or null when the key stays on
    /// the phone.
    fun domCode(keyCode: Int): String? = when {
        keyCode in KeyEvent.KEYCODE_A..KeyEvent.KEYCODE_Z ->
            "Key" + ('A' + (keyCode - KeyEvent.KEYCODE_A))
        keyCode in KeyEvent.KEYCODE_0..KeyEvent.KEYCODE_9 ->
            "Digit" + (keyCode - KeyEvent.KEYCODE_0)
        keyCode in KeyEvent.KEYCODE_NUMPAD_0..KeyEvent.KEYCODE_NUMPAD_9 ->
            "Numpad" + (keyCode - KeyEvent.KEYCODE_NUMPAD_0)
        keyCode in KeyEvent.KEYCODE_F1..KeyEvent.KEYCODE_F12 ->
            "F" + (keyCode - KeyEvent.KEYCODE_F1 + 1)
        else -> when (keyCode) {
            KeyEvent.KEYCODE_SPACE -> "Space"
            KeyEvent.KEYCODE_ENTER -> "Enter"
            KeyEvent.KEYCODE_NUMPAD_ENTER -> "NumpadEnter"
            KeyEvent.KEYCODE_TAB -> "Tab"
            KeyEvent.KEYCODE_ESCAPE -> "Escape"
            KeyEvent.KEYCODE_DEL -> "Backspace"
            KeyEvent.KEYCODE_FORWARD_DEL -> "Delete"
            KeyEvent.KEYCODE_INSERT -> "Insert"
            KeyEvent.KEYCODE_MOVE_HOME -> "Home"
            KeyEvent.KEYCODE_MOVE_END -> "End"
            KeyEvent.KEYCODE_PAGE_UP -> "PageUp"
            KeyEvent.KEYCODE_PAGE_DOWN -> "PageDown"
            KeyEvent.KEYCODE_DPAD_LEFT -> "ArrowLeft"
            KeyEvent.KEYCODE_DPAD_RIGHT -> "ArrowRight"
            KeyEvent.KEYCODE_DPAD_UP -> "ArrowUp"
            KeyEvent.KEYCODE_DPAD_DOWN -> "ArrowDown"
            KeyEvent.KEYCODE_GRAVE -> "Backquote"
            KeyEvent.KEYCODE_MINUS -> "Minus"
            KeyEvent.KEYCODE_EQUALS -> "Equal"
            KeyEvent.KEYCODE_LEFT_BRACKET -> "BracketLeft"
            KeyEvent.KEYCODE_RIGHT_BRACKET -> "BracketRight"
            KeyEvent.KEYCODE_BACKSLASH -> "Backslash"
            KeyEvent.KEYCODE_SEMICOLON -> "Semicolon"
            KeyEvent.KEYCODE_APOSTROPHE -> "Quote"
            KeyEvent.KEYCODE_SLASH -> "Slash"
            KeyEvent.KEYCODE_COMMA -> "Comma"
            KeyEvent.KEYCODE_PERIOD -> "Period"
            KeyEvent.KEYCODE_NUMPAD_DIVIDE -> "NumpadDivide"
            KeyEvent.KEYCODE_NUMPAD_MULTIPLY -> "NumpadMultiply"
            KeyEvent.KEYCODE_NUMPAD_SUBTRACT -> "NumpadSubtract"
            KeyEvent.KEYCODE_NUMPAD_ADD -> "NumpadAdd"
            KeyEvent.KEYCODE_NUMPAD_DOT -> "NumpadDecimal"
            KeyEvent.KEYCODE_NUMPAD_EQUALS -> "NumpadEqual"
            KeyEvent.KEYCODE_NUMPAD_COMMA -> "NumpadComma"
            KeyEvent.KEYCODE_CAPS_LOCK -> "CapsLock"
            KeyEvent.KEYCODE_NUM_LOCK -> "NumLock"
            KeyEvent.KEYCODE_SCROLL_LOCK -> "ScrollLock"
            KeyEvent.KEYCODE_SYSRQ -> "PrintScreen"
            KeyEvent.KEYCODE_BREAK -> "Pause"
            KeyEvent.KEYCODE_MENU -> "ContextMenu"
            else -> null
        }
    }

    /// Modifier codes held while `metaState` was in effect, in the order the
    /// chord presses them (they are released in reverse). Left and right are
    /// kept apart: the host injects them as different physical keys, and a
    /// chord that pressed ControlRight must let ControlRight go.
    fun modifiers(metaState: Int): List<String> {
        val held = ArrayList<String>(4)
        if (metaState and KeyEvent.META_CTRL_MASK != 0) {
            held += if (metaState and KeyEvent.META_CTRL_RIGHT_ON != 0) {
                "ControlRight"
            } else {
                "ControlLeft"
            }
        }
        if (metaState and KeyEvent.META_ALT_MASK != 0) {
            held += if (metaState and KeyEvent.META_ALT_RIGHT_ON != 0) "AltRight" else "AltLeft"
        }
        if (metaState and KeyEvent.META_SHIFT_MASK != 0) {
            held += if (metaState and KeyEvent.META_SHIFT_RIGHT_ON != 0) "ShiftRight" else "ShiftLeft"
        }
        if (metaState and KeyEvent.META_META_MASK != 0) {
            held += if (metaState and KeyEvent.META_META_RIGHT_ON != 0) "MetaRight" else "MetaLeft"
        }
        return held
    }
}
