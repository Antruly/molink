package com.molink.app.net

import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertNull
import org.junit.Assert.assertTrue
import org.junit.Test

class DisplaysTest {

    private fun display(
        index: Int,
        name: String = "",
        width: Int = 1920,
        height: Int = 1080,
        primary: Boolean = false,
    ) = HostDisplay(
        index = index,
        name = name,
        x = 0,
        y = 0,
        width = width,
        height = height,
        primary = primary,
    )

    @Test
    fun `a single monitor never grows a picker`() {
        val state = DisplayState().merge(listOf(display(0, primary = true)), 0)
        assertFalse(state.switchable)
        assertEquals(1, state.displays.size)
    }

    @Test
    fun `welcome picks the captured screen and lists the rest`() {
        val state = DisplayState().merge(
            listOf(display(0, "内置", primary = true), display(1, "外接", 2560, 1440)),
            1,
        )
        assertTrue(state.switchable)
        assertEquals(1, state.current)
        assertEquals(2, state.displays.size)
        assertNull(state.pending)
        assertEquals("外接 · 2560×1440", state.currentDisplay()?.label())
    }

    @Test
    fun `an index-only answer keeps the list and settles the pending switch`() {
        val before = DisplayState(listOf(display(0), display(1)), current = 0, pending = 1)
        val after = before.merge(null, 1)
        assertEquals(1, after.current)
        assertEquals(2, after.displays.size)
        assertNull(after.pending)
    }

    @Test
    fun `a hotplug message keeps the current screen when it names no index`() {
        val before = DisplayState(listOf(display(0), display(1)), current = 1)
        val after = before.merge(
            listOf(display(0), display(1), display(2, "投影", 1280, 720)),
            null,
        )
        assertEquals(1, after.current)
        assertEquals(3, after.displays.size)
    }

    @Test
    fun `another viewer switching settles a pending request too`() {
        val before = DisplayState(
            listOf(display(0), display(1), display(2)),
            current = 0,
            pending = 1,
        )
        val after = before.merge(null, 2)
        assertEquals(2, after.current)
        assertNull(after.pending)
    }

    @Test
    fun `label falls back to the index and drops a missing size`() {
        assertEquals("显示器 2 · 1280×720", display(1, "", 1280, 720).label())
        assertEquals("Desk", display(0, " Desk ", 0, 0).label())
    }

    @Test
    fun `only the primary screen carries a badge`() {
        assertEquals("主屏", display(0, primary = true).badge())
        assertEquals("", display(1).badge())
    }
}
