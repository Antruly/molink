package com.molink.app.net

import org.junit.Assert.assertEquals
import org.junit.Assert.assertNull
import org.junit.Assert.assertTrue
import org.junit.Test

class PhysicalMouseTest {
    @Test
    fun oneNotchUpScrollsUp() {
        val wheel = MouseWheel()
        val n = wheel.take(0f, 1f)
        assertEquals(0, n.dx)
        assertEquals(-1, n.dy)
    }

    @Test
    fun oneNotchDownScrollsDown() {
        val n = MouseWheel().take(0f, -1f)
        assertEquals(1, n.dy)
    }

    @Test
    fun horizontalWheelIsPositiveToTheRight() {
        val n = MouseWheel().take(1f, 0f)
        assertEquals(1, n.dx)
        assertEquals(0, n.dy)
    }

    @Test
    fun precisionWheelCarriesTheFraction() {
        val wheel = MouseWheel()
        // 119 of the 120 ticks that make one notch must not scroll yet.
        var notches = 0
        repeat(119) {
            val n = wheel.take(0f, -1f / 120f)
            assertTrue(n.empty)
        }
        repeat(120) {
            notches += wheel.take(0f, -1f / 120f).dy
        }
        // The 119 carried ticks plus the first tick of the second batch make
        // exactly one notch; the remaining 119 stay in the accumulator.
        assertEquals(1, notches)
        assertEquals(0, wheel.take(0f, 0f).dy)
    }

    @Test
    fun oppositeTicksCancel() {
        val wheel = MouseWheel()
        assertEquals(0, wheel.take(0f, 0.5f).dy)
        assertEquals(0, wheel.take(0f, -0.5f).dy)
        assertEquals(-1, wheel.take(0f, 1.5f).dy)
    }

    @Test
    fun nonFiniteAxisIsIgnored() {
        val wheel = MouseWheel()
        val n = wheel.take(Float.NaN, Float.POSITIVE_INFINITY)
        assertTrue(n.empty)
        assertEquals(-1, wheel.take(0f, 1f).dy)
    }

    @Test
    fun fastSpinIsCappedPerEvent() {
        val n = MouseWheel().take(0f, -40f)
        assertEquals(8, n.dy)
    }

    @Test
    fun buttonsFollowTheHostNumbering() {
        assertEquals(Molk.BUTTON_LEFT, MouseButtons.hostButton(MouseButtons.BUTTON_PRIMARY))
        assertEquals(Molk.BUTTON_RIGHT, MouseButtons.hostButton(MouseButtons.BUTTON_SECONDARY))
        assertEquals(Molk.BUTTON_MIDDLE, MouseButtons.hostButton(MouseButtons.BUTTON_TERTIARY))
        // Back/forward and stylus buttons are not forwarded: the host has no
        // meaning for them, and inventing one would click somewhere.
        assertNull(MouseButtons.hostButton(8))
        assertNull(MouseButtons.hostButton(32))
    }
}
