package com.molink.app.net

import org.junit.Assert.assertFalse
import org.junit.Assert.assertTrue
import org.junit.Test

class DirectoryTlsTest {
    @Test
    fun theBuiltInDirectoryNeverDropsValidation() {
        // The switch is for a self-hosted server; the shipped directory keeps
        // the Cloudflare Origin CA anchor even when the user ticks everything.
        assertFalse(DirectoryTls.relaxedAllowed(DirectoryLookup.DEFAULT_URL, trusted = true))
        assertFalse(DirectoryTls.relaxedAllowed("https://MOLINK.ssvr.top:28430", trusted = true))
        assertFalse(DirectoryTls.relaxedAllowed("https://molink.ssvr.top.", trusted = true))
    }

    @Test
    fun aCustomHttpsDirectoryMayBeTrustedExplicitly() {
        assertTrue(DirectoryTls.relaxedAllowed("https://192.168.2.112:28443", trusted = true))
        assertTrue(DirectoryTls.relaxedAllowed("https://dir.example.lan", trusted = true))
        assertTrue(DirectoryTls.relaxedAllowed(" HTTPS://dir.example.lan:8443/ ", trusted = true))
    }

    @Test
    fun theSwitchOffKeepsValidation() {
        assertFalse(DirectoryTls.relaxedAllowed("https://192.168.2.112:28443", trusted = false))
    }

    @Test
    fun plainHttpHasNoCertificateToTrust() {
        assertFalse(DirectoryTls.relaxedAllowed("http://192.168.2.112:28430", trusted = true))
    }

    @Test
    fun malformedOrHostlessUrlsStayStrict() {
        assertFalse(DirectoryTls.relaxedAllowed("", trusted = true))
        assertFalse(DirectoryTls.relaxedAllowed("not a url", trusted = true))
        assertFalse(DirectoryTls.relaxedAllowed("https://", trusted = true))
    }
}
