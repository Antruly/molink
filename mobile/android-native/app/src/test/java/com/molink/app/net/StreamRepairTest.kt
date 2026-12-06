package com.molink.app.net

import org.junit.Assert.assertFalse
import org.junit.Assert.assertTrue
import org.junit.Test

class StreamRepairTest {

    private fun ask(
        connected: Boolean = true,
        watching: Boolean = true,
        stalled: Boolean = true,
        sinceAskMs: Long = StreamRepair.ASK_INTERVAL_MS,
        asks: Int = 0,
    ) = StreamRepair.shouldAsk(connected, watching, stalled, sinceAskMs, asks)

    @Test
    fun `a stalled picture on a watched session is asked for a keyframe`() {
        assertTrue(ask())
    }

    @Test
    fun `a static desktop with a live stream is a stall only after three seconds`() {
        assertFalse(StreamRepair.stalled(streamPath = true, streamPainted = 120, idleSeconds = 2))
        assertTrue(StreamRepair.stalled(streamPath = true, streamPainted = 120, idleSeconds = 3))
        // No stream picture at all: the tile path has its own banner.
        assertFalse(StreamRepair.stalled(streamPath = true, streamPainted = 0, idleSeconds = 30))
    }

    @Test
    fun `a host that moved the viewer back to tiles is not a stall`() {
        // 无损 switches the route to BGRA tiles; the decoder counter still
        // holds the frames from the stream that ran before it.
        assertFalse(StreamRepair.stalled(streamPath = false, streamPainted = 900, idleSeconds = 30))
    }

    @Test
    fun `a session left on the home page is not repaired`() {
        // The watch lease is off there, so asking would make the host encode a
        // keyframe for a viewer that is not looking.
        assertFalse(ask(watching = false))
    }

    @Test
    fun `a reconnecting session is not repaired`() {
        // The connect path already requests a keyframe on welcome.
        assertFalse(ask(connected = false))
    }

    @Test
    fun `a moving picture is never repaired`() {
        assertFalse(ask(stalled = false))
    }

    @Test
    fun `asks keep a gap so the host is not flooded`() {
        assertFalse(ask(sinceAskMs = StreamRepair.ASK_INTERVAL_MS - 1))
        assertTrue(ask(sinceAskMs = StreamRepair.ASK_INTERVAL_MS))
    }

    @Test
    fun `repair stops after the bounded number of asks`() {
        assertTrue(ask(asks = StreamRepair.MAX_ASKS - 1))
        assertFalse(ask(asks = StreamRepair.MAX_ASKS))
    }
}
