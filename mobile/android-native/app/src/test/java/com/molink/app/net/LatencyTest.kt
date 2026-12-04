package com.molink.app.net

import org.junit.Assert.assertEquals
import org.junit.Assert.assertNull
import org.junit.Test

class LatencyTest {

    @Test
    fun `echo thirty milliseconds ago is a thirty millisecond round trip`() {
        assertEquals(30, rttFromEcho(1_700_000_000_000L, 1_700_000_000_030L))
    }

    @Test
    fun `a pong without our stamp measures nothing`() {
        assertNull(rttFromEcho(0L, 1_700_000_000_000L))
    }

    @Test
    fun `a reply stamped in the future is a clock jump, not a latency`() {
        assertNull(rttFromEcho(1_700_000_000_500L, 1_700_000_000_000L))
    }

    @Test
    fun `a pong older than the silence window is stale, not a measurement`() {
        assertNull(rttFromEcho(1_700_000_000_000L, 1_700_000_006_000L))
        assertEquals(
            MAX_RTT_MS.toInt(),
            rttFromEcho(1_700_000_000_000L, 1_700_000_000_000L + MAX_RTT_MS),
        )
    }

    @Test
    fun `the first sample is shown as measured`() {
        assertEquals(24, smoothRtt(null, 24))
    }

    @Test
    fun `one spike moves the number a quarter, not the whole way`() {
        assertEquals(30, smoothRtt(24, 48))
        assertEquals(41, smoothRtt(30, 74))
    }

    @Test
    fun `tiers are local, distant and touchable-latency`() {
        assertEquals(0, latencyTier(1))
        assertEquals(0, latencyTier(80))
        assertEquals(1, latencyTier(81))
        assertEquals(1, latencyTier(250))
        assertEquals(2, latencyTier(251))
    }
}
