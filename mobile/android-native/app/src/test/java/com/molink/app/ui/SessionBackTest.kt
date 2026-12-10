package com.molink.app.ui

import org.junit.Assert.assertEquals
import org.junit.Test

class SessionBackTest {

    @Test fun `nothing open puts the session away`() {
        assertEquals(
            SessionBackTarget.Leave,
            sessionBackTarget(
                infoOpen = false,
                sessionsOpen = false,
                filesOpen = false,
                qualityOpen = false,
                clipboardOpen = false,
                keysOpen = false,
            ),
        )
    }

    @Test fun `the detail page closes before the panel that opened it`() {
        assertEquals(
            SessionBackTarget.Info,
            sessionBackTarget(
                infoOpen = true,
                sessionsOpen = false,
                filesOpen = false,
                qualityOpen = true,
                clipboardOpen = false,
                keysOpen = false,
            ),
        )
    }

    @Test fun `a full-screen file browser closes instead of the session`() {
        assertEquals(
            SessionBackTarget.Files,
            sessionBackTarget(
                infoOpen = false,
                sessionsOpen = false,
                filesOpen = true,
                qualityOpen = false,
                clipboardOpen = false,
                keysOpen = false,
            ),
        )
    }

    @Test fun `the switcher closes over whatever page opened it`() {
        assertEquals(
            SessionBackTarget.Sessions,
            sessionBackTarget(
                infoOpen = false,
                sessionsOpen = true,
                filesOpen = true,
                qualityOpen = true,
                clipboardOpen = true,
                keysOpen = true,
            ),
        )
    }

    @Test fun `clipboard and key strip are both closed before leaving`() {
        assertEquals(
            SessionBackTarget.Clipboard,
            sessionBackTarget(
                infoOpen = false,
                sessionsOpen = false,
                filesOpen = false,
                qualityOpen = false,
                clipboardOpen = true,
                keysOpen = true,
            ),
        )
        assertEquals(
            SessionBackTarget.KeyStrip,
            sessionBackTarget(
                infoOpen = false,
                sessionsOpen = false,
                filesOpen = false,
                qualityOpen = false,
                clipboardOpen = false,
                keysOpen = true,
            ),
        )
    }
}
