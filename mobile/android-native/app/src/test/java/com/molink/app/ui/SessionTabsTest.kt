package com.molink.app.ui

import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertTrue
import org.junit.Test

class SessionTabsTest {

    @Test fun `a host with files shows both tabs`() {
        assertEquals(
            listOf(SessionTab.Picture, SessionTab.Files),
            SessionTabs.available(files = true),
        )
    }

    @Test fun `a host without files shows only the picture`() {
        assertEquals(listOf(SessionTab.Picture), SessionTabs.available(files = false))
    }

    @Test fun `tapping the current tab is not a switch`() {
        assertFalse(SessionTabs.switches(SessionTab.Files, SessionTab.Files))
        assertTrue(SessionTabs.switches(SessionTab.Files, SessionTab.Picture))
        assertEquals(SessionTab.Files, SessionTab.Picture.other())
    }

    @Test fun `a file request lands on the files tab`() {
        assertEquals(SessionTab.Files, SessionTabs.forFilesRequest(true))
        assertEquals(SessionTab.Picture, SessionTabs.forFilesRequest(false))
    }
}
