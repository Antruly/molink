package com.molink.app.net

import org.junit.Assert.assertEquals
import org.junit.Assert.assertTrue
import org.junit.Test

/// The chord order is a protocol detail a phone user cannot see; if the
/// release order were wrong the host would hold a modifier (Ctrl stuck down
/// makes every following letter a shortcut), so it is pinned here.
class ComboKeysTest {
    @Test
    fun modifiersWrapTheKeyInMirrorOrder() {
        assertEquals(
            listOf(
                "ControlLeft" to true,
                "ShiftLeft" to true,
                "Escape" to true,
                "Escape" to false,
                "ShiftLeft" to false,
                "ControlLeft" to false,
            ),
            chordEvents(listOf("ControlLeft", "ShiftLeft"), "Escape"),
        )
    }

    @Test
    fun plainKeyIsJustDownAndUp() {
        assertEquals(
            listOf("Tab" to true, "Tab" to false),
            chordEvents(emptyList(), "Tab"),
        )
    }

    @Test
    fun singleModifierChordReleasesIt() {
        assertEquals(
            listOf(
                "ControlLeft" to true,
                "KeyC" to true,
                "KeyC" to false,
                "ControlLeft" to false,
            ),
            chordEvents(listOf("ControlLeft"), "KeyC"),
        )
    }

    @Test
    fun everyPressHasAMatchingRelease() {
        val events = chordEvents(listOf("ControlLeft", "AltLeft"), "KeyZ")
        for (code in events.map { it.first }.distinct()) {
            assertTrue("$code pressed", events.contains(code to true))
            assertTrue("$code released", events.contains(code to false))
        }
    }

    @Test
    fun tapEventsMatchesAnEmptyChord() {
        assertEquals(chordEvents(emptyList(), "Enter"), tapEvents("Enter"))
    }
}
