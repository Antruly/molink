package com.molink.app.net

import org.junit.Assert.assertEquals
import org.junit.Assert.assertNull
import org.junit.Test

/// The home page refuses an address this rejects, so a typo must never come
/// back as a parsed host: a doubled address used to reach OkHttp and crash
/// the whole app from the connect coroutine.
class MolinkAddressTest {
    @Test
    fun bareHostUsesTheDefaultPort() {
        assertEquals("192.168.1.10" to 28418, MolinkAddress.parse("192.168.1.10"))
    }

    @Test
    fun hostAndPortAreSplit() {
        assertEquals("10.0.2.2" to 40731, MolinkAddress.parse(" 10.0.2.2:40731 "))
    }

    @Test
    fun urlsAreAccepted() {
        assertEquals("host.example" to 28418, MolinkAddress.parse("ws://host.example/ws/session"))
        assertEquals("host.example" to 8443, MolinkAddress.parse("https://host.example:8443/"))
    }

    @Test
    fun bracketedIpv6KeepsItsColons() {
        assertEquals("::1" to 28418, MolinkAddress.parse("[::1]"))
        assertEquals("fe80::1" to 40702, MolinkAddress.parse("[fe80::1]:40702"))
    }

    @Test
    fun doubledAddressIsRejected() {
        // Two addresses pasted together: the old parser treated the whole
        // string as the host and built "ws://…:40701:40701", which threw
        // IllegalArgumentException inside the connect coroutine.
        assertNull(MolinkAddress.parse("10.0.2.2:4070110.0.2.2:40701"))
        assertNull(MolinkAddress.parse("127.0.0.1:407127.0.0.1:40701"))
    }

    @Test
    fun whitespaceAndBadPortsAreRejected() {
        assertNull(MolinkAddress.parse("   "))
        assertNull(MolinkAddress.parse("host:0"))
        assertNull(MolinkAddress.parse("host:70000"))
        assertNull(MolinkAddress.parse("host:abc"))
        assertNull(MolinkAddress.parse("[::1"))
        assertNull(MolinkAddress.parse("bad host"))
    }
}
