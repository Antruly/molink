package com.molink.app.store

import com.molink.app.net.ConnectionState
import com.molink.app.net.HostSession
import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertTrue
import org.junit.Test

class SessionFilterTest {

    private fun connected() = ConnectionState.Connected(hostSession())

    private fun hostSession() = HostSession(
        session = "s",
        protocol = 1,
        service = "molink",
        version = "0.12.68",
        screenWidth = 640,
        screenHeight = 360,
        tileWidth = 64,
        tileHeight = 36,
        tileCodec = "bgra",
        captureBackend = "synthetic",
        synthetic = true,
        videoMode = "tiles",
        streamCodecs = emptyList(),
        pushSupported = false,
    )

    @Test
    fun `all keeps every card including a dead socket`() {
        assertTrue(SessionFilter.ALL.shows(connected()))
        assertTrue(SessionFilter.ALL.shows(ConnectionState.Connecting("正在连接")))
        assertTrue(SessionFilter.ALL.shows(ConnectionState.Reconnecting(2, "network")))
        assertTrue(SessionFilter.ALL.shows(ConnectionState.Failed("连不上")))
        assertTrue(SessionFilter.ALL.shows(null))
        assertTrue(SessionFilter.ALL.shows(ConnectionState.Idle))
    }

    @Test
    fun `active keeps sockets that still carry a picture`() {
        assertTrue(SessionFilter.ACTIVE.shows(connected()))
        assertTrue(SessionFilter.ACTIVE.shows(ConnectionState.Connecting("正在连接")))
        assertTrue(SessionFilter.ACTIVE.shows(ConnectionState.Reconnecting(2, "network")))
    }

    @Test
    fun `active folds away failed and idle cards`() {
        assertFalse(SessionFilter.ACTIVE.shows(ConnectionState.Failed("连不上")))
        assertFalse(SessionFilter.ACTIVE.shows(ConnectionState.Idle))
        assertFalse(SessionFilter.ACTIVE.shows(null))
    }

    @Test
    fun `an unknown or missing stored value falls back to all`() {
        assertEquals(SessionFilter.ALL, SessionFilter.fromWire(null))
        assertEquals(SessionFilter.ALL, SessionFilter.fromWire(""))
        assertEquals(SessionFilter.ALL, SessionFilter.fromWire("bogus"))
        assertEquals(SessionFilter.ACTIVE, SessionFilter.fromWire("active"))
        assertEquals("all", SessionFilter.ALL.wire)
    }
}
