package com.molink.app.ui

import org.junit.Assert.assertFalse
import org.junit.Assert.assertTrue
import org.junit.Test

class FileChromeTest {

    @Test fun `a landscape screen with the keyboard up is compact`() {
        // Measured on 2340x1080 with the keyboard shown: the panel body left
        // the file list a hair over 100 dp.
        assertTrue(FileChrome.compact(110f))
    }

    @Test fun `the threshold itself is compact`() {
        assertTrue(FileChrome.compact(FileChrome.COMPACT_HEIGHT_DP - 1f))
        assertFalse(FileChrome.compact(FileChrome.COMPACT_HEIGHT_DP))
    }

    @Test fun `a landscape screen without the keyboard keeps its rows`() {
        assertFalse(FileChrome.compact(350f))
    }

    @Test fun `a portrait screen with the keyboard up keeps its rows`() {
        assertFalse(FileChrome.compact(480f))
    }

    @Test fun `a tall screen is never compact`() {
        assertFalse(FileChrome.compact(851f))
    }
}
