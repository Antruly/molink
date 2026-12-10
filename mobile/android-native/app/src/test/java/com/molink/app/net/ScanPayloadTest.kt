package com.molink.app.net

import org.junit.Assert.assertEquals
import org.junit.Assert.assertNull
import org.junit.Assert.assertTrue
import org.junit.Test

/// The QR payload the desktop renders and the phone reads back. These cases are
/// the contract between the two: a change on one side that the other cannot read
/// shows up here.
class ScanPayloadTest {

    @Test
    fun readsTheFullDesktopUri() {
        val target = ScanPayload.parse(
            "molink://connect?id=HAESUPXRM&host=192.168.2.112&port=28418&name=DESKTOP-A",
        )!!
        assertEquals("HAESUPXRM", target.id)
        assertEquals("192.168.2.112", target.host)
        assertEquals(28418, target.port)
        assertEquals("DESKTOP-A", target.name)
        // Same network: the LAN address is used, no directory round trip.
        assertEquals("192.168.2.112:28418", target.address())
    }

    @Test
    fun aPublicAddressPrefersTheDirectoryId() {
        // A WAN address in a code is a router's, which may have moved; the ID
        // still resolves. The LAN fallback stays available on the card.
        val target = ScanPayload.parse(
            "molink://connect?id=HAE-SUP-XRM&host=203.0.113.9&port=28418",
        )!!
        assertEquals("HAE-SUP-XRM", target.id?.let { DeviceId.display(it) })
        assertEquals("HAE-SUP-XRM", target.address())
        assertEquals("203.0.113.9:28418", target.lanEndpoint())
    }

    @Test
    fun anIdOnlyCodeStillConnects() {
        val target = ScanPayload.parse("molink://connect?id=HAE-SUP-XRM")!!
        assertEquals("HAE-SUP-XRM", target.address())
        assertNull(target.lanEndpoint())
    }

    @Test
    fun aCodeWithoutAQueryUsesItsPathAsTheId() {
        assertEquals("HAE-SUP-XRM", ScanPayload.parse("molink://HAE-SUP-XRM")!!.address())
    }

    @Test
    fun percentEncodedNamesAreDecoded() {
        val target = ScanPayload.parse(
            "molink://connect?id=HAESUPXRM&host=10.0.0.5&port=28418&name=%E5%8A%9E%E5%85%AC%E5%AE%A4",
        )!!
        assertEquals("办公室", target.name)
        assertEquals("办公室", target.label())
    }

    @Test
    fun plainAddressAndPlainIdAreAccepted() {
        val byAddress = ScanPayload.parse("192.168.1.5")!!
        assertEquals("192.168.1.5", byAddress.host)
        assertEquals(28418, byAddress.port)
        assertEquals("192.168.1.5:28418", byAddress.address())

        val byId = ScanPayload.parse("HAE-SUP-XRM")!!
        assertEquals("HAE-SUP-XRM", byId.address())
    }

    @Test
    fun anUnknownPayloadIsRefused() {
        // A website QR or a shopping label must not turn into a dial to
        // example.com:28418.
        assertNull(ScanPayload.parse("https://example.com/promo"))
        assertNull(ScanPayload.parse("WIFI:S:home;T:WPA;P:secret;;"))
        assertNull(ScanPayload.parse(""))
        assertNull(ScanPayload.parse("molink://connect?port=28418"))
    }

    @Test
    fun localAddressesCoverTheUsualLanRanges() {
        for (host in listOf("10.1.2.3", "172.16.0.9", "192.168.0.7", "127.0.0.1", "169.254.3.4", "desk.local", "nas")) {
            assertTrue(host, ScanPayload.isLocal(host))
        }
        for (host in listOf("8.8.8.8", "203.0.113.9", "example.com", "2408:8207::1")) {
            assertTrue(host, !ScanPayload.isLocal(host))
        }
    }
}
