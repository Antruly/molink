package com.molink.remote

import org.junit.Assert.assertEquals
import org.junit.Test

/**
 * The exact wire format between lib/shell-clipboard.ts and MolinkClipboard.
 * The page parses these strings with JSON.parse, so field names and escaping
 * are part of the contract.
 */
class ClipboardProtocolTest {

    @Test
    fun aReadReturnsOkAndTheText() {
        assertEquals(
            "{\"ok\":true,\"text\":\"hello\"}",
            ClipboardJson.getResult("hello"),
        )
    }

    @Test
    fun anEmptyClipboardIsStillOk() {
        // Empty is not an error: the page shows the Android 10+ hint instead
        // of sending an empty paste to the host.
        assertEquals(
            "{\"ok\":true,\"text\":\"\"}",
            ClipboardJson.getResult(""),
        )
    }

    @Test
    fun textIsJsonEscaped() {
        assertEquals(
            "{\"ok\":true,\"text\":\"a\\\"b\\\\c\\nd\\te\"}",
            ClipboardJson.getResult("a\"b\\c\nd\te"),
        )
        // Non-ASCII stays literal; JSON.parse accepts it.
        assertEquals(
            "{\"ok\":true,\"text\":\"中文\"}",
            ClipboardJson.getResult("中文"),
        )
        assertEquals("\"\\u0001\"", ClipboardJson.quote("\u0001"))
    }

    @Test
    fun writesAcknowledgeWithOkOnly() {
        assertEquals("{\"ok\":true}", ClipboardJson.setResult())
    }

    @Test
    fun failuresCarryAnErrorCodeAndNeverText() {
        assertEquals(
            "{\"ok\":false,\"error\":\"background\"}",
            ClipboardJson.error(ClipboardJson.ERROR_BACKGROUND),
        )
        assertEquals(
            "{\"ok\":false,\"error\":\"untrusted\"}",
            ClipboardJson.error(ClipboardJson.ERROR_UNTRUSTED),
        )
        assertEquals(
            "{\"ok\":false,\"error\":\"unavailable\"}",
            ClipboardJson.error(ClipboardJson.ERROR_UNAVAILABLE),
        )
    }
}
