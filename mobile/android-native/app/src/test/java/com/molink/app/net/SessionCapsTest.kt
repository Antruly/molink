package com.molink.app.net

import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertTrue
import org.junit.Test

class SessionCapsTest {
    @Test
    fun legacyHostWithoutCapabilitiesAllowsEverything() {
        val caps = SessionCaps.of(emptyMap())
        assertEquals(SessionCaps.all, caps)
        assertFalse(caps.viewOnly)
        assertTrue(caps.files)
        assertTrue(caps.clipboard)
    }

    @Test
    fun viewOnlyHostRefusesInputFilesAndClipboard() {
        val caps = SessionCaps.of(
            mapOf(
                "screen" to true,
                "input" to false,
                "clipboard_read" to false,
                "clipboard_write" to false,
                "files_read" to false,
                "files_write" to false,
                "audio" to true,
            ),
        )
        assertTrue(caps.viewOnly)
        assertTrue(caps.screen)
        assertFalse(caps.files)
        assertFalse(caps.clipboard)
        assertTrue(caps.audio)
    }

    @Test
    fun assistHostKeepsInputButNoFilesOrClipboard() {
        val caps = SessionCaps.of(
            mapOf("input" to true, "files_read" to false, "files_write" to false),
        )
        assertFalse(caps.viewOnly)
        assertTrue(caps.input)
        assertFalse(caps.files)
        assertTrue(caps.clipboard)
    }

    @Test
    fun missingKeyFallsBackToAllowed() {
        val caps = SessionCaps.of(mapOf("input" to false))
        assertFalse(caps.input)
        assertTrue(caps.files)
        assertTrue(caps.clipboardRead)
    }

    @Test
    fun oneFileDirectionIsEnoughToOpenThePanel() {
        val readOnly = SessionCaps.of(mapOf("files_read" to true, "files_write" to false))
        assertTrue(readOnly.files)
        assertFalse(readOnly.filesWrite)
        val writeOnly = SessionCaps.of(mapOf("files_read" to false, "files_write" to true))
        assertTrue(writeOnly.files)
    }

    @Test
    fun clipboardReadAndWriteAreSeparate() {
        val readOnly = SessionCaps.of(mapOf("clipboard_read" to true, "clipboard_write" to false))
        assertTrue(readOnly.clipboard)
        assertFalse(readOnly.clipboardWrite)
        assertTrue(readOnly.clipboardRead)
    }

    @Test
    fun unknownKeysAreIgnored() {
        val caps = SessionCaps.of(mapOf("future_bit" to false, "input" to true))
        assertEquals(SessionCaps.all, caps)
    }
}
