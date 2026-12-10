package com.molink.app.net

import org.junit.Assert.assertEquals
import org.junit.Assert.assertNotNull
import org.junit.Assert.assertNull
import org.junit.Assert.assertTrue
import org.junit.Test

class ClipboardTextTest {
    @Test
    fun chineseCountsCharsButMeasuresBytes() {
        assertEquals(6, ClipboardText.byteSize("中文"))
        assertEquals("2 字 · 6 字节", ClipboardText.summary("中文"))
    }

    @Test
    fun emptyTextHasNothingToSend() {
        assertNotNull(ClipboardText.sendable(""))
    }

    @Test
    fun textOverTheHostCapIsRefused() {
        // A Chinese string of 70k characters is ~210 KB on the wire: under the
        // host's 192 KiB socket cap only after it is measured in bytes, which
        // is the mistake this rule exists to prevent.
        val big = "汉".repeat(70_000)
        assertNull(ClipboardText.sendable("ok"))
        assertNotNull(ClipboardText.sendable(big))
        assertTrue(big.length < ClipboardText.MAX_BYTES)
    }

    @Test
    fun previewFoldsLinesAndBlanks() {
        assertEquals("a b c", ClipboardText.preview("a\n\n   b\t\tc\r\n"))
    }

    @Test
    fun previewIsBounded() {
        val long = "x".repeat(1000)
        val shown = ClipboardText.preview(long, limit = 20)
        assertEquals("x".repeat(20) + "…", shown)
    }
}
