package com.molink.app.store

import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertTrue
import org.junit.Test

class BrowseMemoryTest {

    @Test
    fun `a host that was never browsed opens the volume list`() {
        assertEquals("", BrowseMemory.startPath(null))
        assertEquals("", BrowseMemory.startPath(""))
        assertEquals("", BrowseMemory.startPath("   "))
    }

    @Test
    fun `a saved folder is reopened as it was stored`() {
        assertEquals("/home/zwy/molink-target", BrowseMemory.startPath("/home/zwy/molink-target"))
        assertEquals("C:\\Users\\Docker\\Desktop", BrowseMemory.startPath("  C:\\Users\\Docker\\Desktop "))
    }

    @Test
    fun `a failed restore of the saved folder falls back to the roots`() {
        assertTrue(
            BrowseMemory.staleRestore("/home/zwy/gone", "/home/zwy/gone"),
        )
        // Whitespace around a stored path must not defeat the comparison.
        assertTrue(BrowseMemory.staleRestore("D:\\share", " D:\\share "))
    }

    @Test
    fun `a failed tap on another folder keeps the current page`() {
        // Navigating into a folder that vanished is not a restore: the user is
        // somewhere else and the error belongs on that page.
        assertFalse(
            BrowseMemory.staleRestore("/home/zwy/other", "/home/zwy/molink-target"),
        )
        // The roots request carries an empty path and can never be a restore.
        assertFalse(BrowseMemory.staleRestore("", "/home/zwy/molink-target"))
        // A host without a remembered folder has nothing to fall back from.
        assertFalse(BrowseMemory.staleRestore("/home/zwy/x", null))
        assertFalse(BrowseMemory.staleRestore("/home/zwy/x", ""))
    }
}
