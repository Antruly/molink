package com.molink.remote

import org.junit.Assert.assertEquals
import org.junit.Assert.assertTrue
import org.junit.Test

class ModifierKeysTest {

    @Test
    fun noModifierDegradesToAPlainCharacter() {
        val press = ModifierKeys.press(
            ctrl = false, alt = false, shift = false, win = false, label = "c",
        )
        assertEquals(emptyList<String>(), press.modifiers)
        assertEquals("c", press.key)
        assertEquals(
            "window.molinkKeys && window.molinkKeys([], \"c\")",
            ModifierKeys.callScript(press),
        )
    }

    @Test
    fun eachSwitchMapsToItsModifier() {
        assertEquals(listOf("ctrl"), ModifierKeys.modifiers(true, false, false, false))
        assertEquals(listOf("alt"), ModifierKeys.modifiers(false, true, false, false))
        assertEquals(listOf("shift"), ModifierKeys.modifiers(false, false, true, false))
        assertEquals(listOf("win"), ModifierKeys.modifiers(false, false, false, true))
    }

    @Test
    fun modifiersArriveInCanonicalOrder() {
        assertEquals(
            listOf("ctrl", "alt", "shift", "win"),
            ModifierKeys.modifiers(true, true, true, true),
        )
        assertEquals(
            listOf("ctrl", "shift"),
            ModifierKeys.modifiers(true, false, true, false),
        )
    }

    @Test
    fun theCommonCombosMapToTheExpectedPress() {
        assertEquals(
            listOf(
                KeyPress(listOf("ctrl"), "c"),
                KeyPress(listOf("ctrl"), "v"),
                KeyPress(listOf("ctrl"), "x"),
                KeyPress(listOf("ctrl"), "z"),
                KeyPress(listOf("alt"), "Tab"),
                KeyPress(listOf("ctrl", "shift"), "Escape"),
            ),
            ModifierKeys.COMBOS,
        )
    }

    @Test
    fun labelsBecomeBrowserKeyValues() {
        assertEquals("Escape", ModifierKeys.keyForLabel("Esc"))
        assertEquals("Tab", ModifierKeys.keyForLabel("Tab"))
        assertEquals("Enter", ModifierKeys.keyForLabel("Enter"))
        assertEquals("Backspace", ModifierKeys.keyForLabel("⌫"))
        assertEquals("ArrowUp", ModifierKeys.keyForLabel("↑"))
        assertEquals("ArrowDown", ModifierKeys.keyForLabel("↓"))
        assertEquals("ArrowLeft", ModifierKeys.keyForLabel("←"))
        assertEquals("ArrowRight", ModifierKeys.keyForLabel("→"))
        // Ordinary characters are passed through untouched.
        assertEquals("c", ModifierKeys.keyForLabel("c"))
        assertEquals("", ModifierKeys.keyForLabel("  "))
    }

    @Test
    fun scriptPressesTheModifierThenTheKey() {
        val press = KeyPress(listOf("ctrl", "shift"), "Escape")
        assertEquals(
            "window.molinkKeys && window.molinkKeys([\"ctrl\",\"shift\"], \"Escape\")",
            ModifierKeys.callScript(press),
        )
    }

    @Test
    fun unknownAndDuplicateModifiersAreNormalised() {
        assertEquals(
            "window.molinkKeys && window.molinkKeys([\"ctrl\",\"shift\"], \"c\")",
            ModifierKeys.callScript(listOf("Shift", "bogus", "control", "shift"), "c"),
        )
    }

    @Test
    fun keyLabelsAreEscapedForJavaScript() {
        assertEquals("\"a\\\"b\"", ModifierKeys.jsString("a\"b"))
        assertEquals("\"a\\\\b\"", ModifierKeys.jsString("a\\b"))
        assertEquals("\"a\\nb\"", ModifierKeys.jsString("a\nb"))
        assertEquals("\"中\"", ModifierKeys.jsString("中"))
    }

    @Test
    fun displayLabelsReadLikeShortcuts() {
        assertEquals("Ctrl+C", ModifierKeys.displayLabel(KeyPress(listOf("ctrl"), "c")))
        assertEquals(
            "Ctrl+Shift+Esc",
            ModifierKeys.displayLabel(KeyPress(listOf("ctrl", "shift"), "Escape")),
        )
        assertTrue(
            ModifierKeys.displayLabel(KeyPress(listOf("alt"), "Tab")) == "Alt+Tab",
        )
    }
}
