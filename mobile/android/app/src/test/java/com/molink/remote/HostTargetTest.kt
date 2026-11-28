package com.molink.remote

import org.junit.Assert.assertEquals
import org.junit.Assert.assertNull
import org.junit.Assert.assertTrue
import org.junit.Test

class HostTargetTest {

    @Test
    fun bareHostUsesTheDefaultPort() {
        assertEquals(HostTarget("192.168.1.10", 28418), HostTarget.parse("192.168.1.10"))
        assertEquals(HostTarget("host.local", 28418), HostTarget.parse(" host.local "))
    }

    @Test
    fun explicitPortsAndFullUrlsAreAccepted() {
        assertEquals(HostTarget("10.0.0.5", 9000), HostTarget.parse("10.0.0.5:9000"))
        assertEquals(
            HostTarget("example.com", 8443),
            HostTarget.parse("https://example.com:8443/some/path?x=1#frag"),
        )
    }

    @Test
    fun ipv6NeedsBracketsOnlyWhenAPortFollows() {
        assertEquals(HostTarget("fe80::1", 28418), HostTarget.parse("fe80::1"))
        assertEquals(HostTarget("fe80::1", 28418), HostTarget.parse("[fe80::1]"))
        assertEquals(HostTarget("fe80::1", 1234), HostTarget.parse("[fe80::1]:1234"))
    }

    @Test
    fun invalidInputIsRejected() {
        assertNull(HostTarget.parse(""))
        assertNull(HostTarget.parse("   "))
        assertNull(HostTarget.parse("host:0"))
        assertNull(HostTarget.parse("host:70000"))
        assertNull(HostTarget.parse("host:abc"))
        assertNull(HostTarget.parse("[fe80::1"))
        assertNull(HostTarget.parse("has space"))
    }

    @Test
    fun invalidPortDetectionDistinguishesTextFromShape() {
        assertTrue(HostTarget.hasInvalidPort("host:abc"))
        assertTrue(HostTarget.hasInvalidPort("host:70000"))
        assertTrue(HostTarget.hasInvalidPort("[fe80::1]:0"))
        assertEquals(false, HostTarget.hasInvalidPort("host:1234"))
        assertEquals(false, HostTarget.hasInvalidPort("bare.host"))
        assertEquals(false, HostTarget.hasInvalidPort("[fe80::1]"))
    }

    @Test
    fun sessionUrlOpensThePopoutDirectlyWithTheCode() {
        val url = HostTarget("192.168.1.10", 28418).sessionUrl(null, " 123456 ")
        assertEquals(
            "http://192.168.1.10:28418/?popout=1" +
                "&host=192.168.1.10&port=28418&token=123456" +
                "&intent=desktop&touch=1",
            url,
        )
    }

    @Test
    fun sessionUrlPercentEncodesValues() {
        val url = HostTarget("host", 1).sessionUrl("a b", "x&y=z")
        assertTrue(url.contains("token=x%26y%3Dz"))
        assertTrue(url.contains("client=a%20b"))
    }

    @Test
    fun ipv6AuthorityIsBracketedWhileTheHostParamIsBare() {
        val target = HostTarget.parse("[fe80::1]:28418")!!
        assertEquals("[fe80::1]:28418", target.authority)
        assertEquals(
            "http://[fe80::1]:28418/?popout=1" +
                "&host=fe80%3A%3A1&port=28418&token=1" +
                "&intent=desktop&touch=1",
            target.sessionUrl(null, "1"),
        )
    }

    @Test
    fun emptyClientTokenIsOmitted() {
        val url = HostTarget("host", 28418).sessionUrl("   ", "1")
        assertEquals(false, url.contains("client="))
    }

    @Test
    fun encodeLeavesOnlyUnreservedCharactersAlone() {
        assertEquals("Az09-._~", HostTarget.encode("Az09-._~"))
        assertEquals("%2F%3A%5B%20%5D%40%21", HostTarget.encode("/:[ ]@!"))
        assertEquals("%E4%B8%AD", HostTarget.encode("中"))
    }
}
