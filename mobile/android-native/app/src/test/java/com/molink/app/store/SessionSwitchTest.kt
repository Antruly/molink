package com.molink.app.store

import org.junit.Assert.assertEquals
import org.junit.Assert.assertNull
import org.junit.Test

class SessionSwitchTest {

    @Test fun `a renamed row keeps its address`() {
        assertEquals("10.0.2.2:40701", switchRowAddress("Desk-A", "10.0.2.2:40701"))
    }

    @Test fun `an address-titled row does not repeat the address`() {
        assertNull(switchRowAddress("10.0.2.2:40701", "10.0.2.2:40701"))
    }

    @Test fun `a blank title is the address and adds no second line`() {
        assertNull(switchRowAddress("  ", "10.0.2.2:40731"))
    }

    @Test fun `an address is split so the port can survive an ellipsis`() {
        val parts = splitHostLabel("10.0.2.2:40731")
        assertEquals("10.0.2.2", parts.head)
        assertEquals(":40731", parts.port)
    }

    @Test fun `a name with a digit tail is not an address`() {
        val parts = splitHostLabel("Desk-A")
        assertEquals("Desk-A", parts.head)
        assertNull(parts.port)
    }

    @Test fun `an id stays whole`() {
        assertEquals("HAE-SUP-XRM", splitHostLabel("HAE-SUP-XRM").head)
        assertNull(splitHostLabel("HAE-SUP-XRM").port)
    }

    @Test fun `a non numeric tail is not a port`() {
        val parts = splitHostLabel("my-pc:work")
        assertEquals("my-pc:work", parts.head)
        assertNull(parts.port)
    }
}
