package com.molink.app.net

import android.view.KeyEvent
import org.junit.Assert.assertEquals
import org.junit.Assert.assertNull
import org.junit.Test

/// The physical keyboard's mapping: a hardware key becomes the DOM code the
/// host injects, and the phone's real modifiers become the chord around it.
class HardwareKeysTest {
    @Test
    fun lettersAndDigitsKeepTheirPhysicalName() {
        assertEquals("KeyA", HardwareKeys.domCode(KeyEvent.KEYCODE_A))
        assertEquals("KeyQ", HardwareKeys.domCode(KeyEvent.KEYCODE_Q))
        assertEquals("KeyZ", HardwareKeys.domCode(KeyEvent.KEYCODE_Z))
        assertEquals("Digit0", HardwareKeys.domCode(KeyEvent.KEYCODE_0))
        assertEquals("Digit7", HardwareKeys.domCode(KeyEvent.KEYCODE_7))
        assertEquals("Digit9", HardwareKeys.domCode(KeyEvent.KEYCODE_9))
    }

    @Test
    fun punctuationUsesTheDomNames() {
        assertEquals("Comma", HardwareKeys.domCode(KeyEvent.KEYCODE_COMMA))
        assertEquals("Period", HardwareKeys.domCode(KeyEvent.KEYCODE_PERIOD))
        assertEquals("Slash", HardwareKeys.domCode(KeyEvent.KEYCODE_SLASH))
        assertEquals("Backquote", HardwareKeys.domCode(KeyEvent.KEYCODE_GRAVE))
        assertEquals("Minus", HardwareKeys.domCode(KeyEvent.KEYCODE_MINUS))
        assertEquals("Equal", HardwareKeys.domCode(KeyEvent.KEYCODE_EQUALS))
        assertEquals("BracketLeft", HardwareKeys.domCode(KeyEvent.KEYCODE_LEFT_BRACKET))
        assertEquals("Backslash", HardwareKeys.domCode(KeyEvent.KEYCODE_BACKSLASH))
        assertEquals("Semicolon", HardwareKeys.domCode(KeyEvent.KEYCODE_SEMICOLON))
        assertEquals("Quote", HardwareKeys.domCode(KeyEvent.KEYCODE_APOSTROPHE))
    }

    @Test
    fun editingAndNavigationKeys() {
        assertEquals("Space", HardwareKeys.domCode(KeyEvent.KEYCODE_SPACE))
        assertEquals("Enter", HardwareKeys.domCode(KeyEvent.KEYCODE_ENTER))
        assertEquals("Tab", HardwareKeys.domCode(KeyEvent.KEYCODE_TAB))
        assertEquals("Escape", HardwareKeys.domCode(KeyEvent.KEYCODE_ESCAPE))
        // KEYCODE_DEL is the backspace key on Android, FORWARD_DEL is Delete.
        assertEquals("Backspace", HardwareKeys.domCode(KeyEvent.KEYCODE_DEL))
        assertEquals("Delete", HardwareKeys.domCode(KeyEvent.KEYCODE_FORWARD_DEL))
        assertEquals("ArrowLeft", HardwareKeys.domCode(KeyEvent.KEYCODE_DPAD_LEFT))
        assertEquals("ArrowDown", HardwareKeys.domCode(KeyEvent.KEYCODE_DPAD_DOWN))
        assertEquals("Home", HardwareKeys.domCode(KeyEvent.KEYCODE_MOVE_HOME))
        assertEquals("End", HardwareKeys.domCode(KeyEvent.KEYCODE_MOVE_END))
        assertEquals("PageUp", HardwareKeys.domCode(KeyEvent.KEYCODE_PAGE_UP))
        assertEquals("PageDown", HardwareKeys.domCode(KeyEvent.KEYCODE_PAGE_DOWN))
        assertEquals("F1", HardwareKeys.domCode(KeyEvent.KEYCODE_F1))
        assertEquals("F12", HardwareKeys.domCode(KeyEvent.KEYCODE_F12))
        assertEquals("CapsLock", HardwareKeys.domCode(KeyEvent.KEYCODE_CAPS_LOCK))
    }

    @Test
    fun phoneKeysStayOnThePhone() {
        // Back must keep closing panels and then the session (SessionBack).
        assertNull(HardwareKeys.domCode(KeyEvent.KEYCODE_BACK))
        assertNull(HardwareKeys.domCode(KeyEvent.KEYCODE_HOME))
        assertNull(HardwareKeys.domCode(KeyEvent.KEYCODE_VOLUME_UP))
        assertNull(HardwareKeys.domCode(KeyEvent.KEYCODE_VOLUME_DOWN))
        assertNull(HardwareKeys.domCode(KeyEvent.KEYCODE_POWER))
        // Modifiers are sent around the key, never as a key of their own:
        // a lone modifier left down on the host would swallow every later
        // keystroke.
        assertNull(HardwareKeys.domCode(KeyEvent.KEYCODE_CTRL_LEFT))
        assertNull(HardwareKeys.domCode(KeyEvent.KEYCODE_SHIFT_RIGHT))
        assertNull(HardwareKeys.domCode(KeyEvent.KEYCODE_ALT_LEFT))
        assertNull(HardwareKeys.domCode(KeyEvent.KEYCODE_META_LEFT))
    }

    @Test
    fun modifiersArePressedOuterFirst() {
        val ctrlShift = KeyEvent.META_CTRL_ON or KeyEvent.META_SHIFT_ON
        assertEquals(listOf("ControlLeft", "ShiftLeft"), HardwareKeys.modifiers(ctrlShift))
        val all = KeyEvent.META_CTRL_ON or KeyEvent.META_ALT_ON or
            KeyEvent.META_SHIFT_ON or KeyEvent.META_META_ON
        assertEquals(
            listOf("ControlLeft", "AltLeft", "ShiftLeft", "MetaLeft"),
            HardwareKeys.modifiers(all),
        )
        assertEquals(emptyList<String>(), HardwareKeys.modifiers(0))
    }

    @Test
    fun theSideThatWasHeldIsTheSideReleased() {
        val rightCtrl = KeyEvent.META_CTRL_ON or KeyEvent.META_CTRL_RIGHT_ON
        assertEquals(listOf("ControlRight"), HardwareKeys.modifiers(rightCtrl))
        val rightShift = KeyEvent.META_SHIFT_ON or KeyEvent.META_SHIFT_RIGHT_ON
        assertEquals(listOf("ShiftRight"), HardwareKeys.modifiers(rightShift))
        // Caps Lock alone is not a modifier for the host: it goes as its own
        // key press so the host toggles it exactly once.
        assertEquals(emptyList<String>(), HardwareKeys.modifiers(KeyEvent.META_CAPS_LOCK_ON))
    }
}
