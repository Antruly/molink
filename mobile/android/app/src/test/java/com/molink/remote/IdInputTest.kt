package com.molink.remote

import org.junit.Assert.assertFalse
import org.junit.Assert.assertTrue
import org.junit.Test

class IdInputTest {

    @Test
    fun deviceIdsAreRecognised() {
        assertTrue(DeviceId.looksLikeId("GHQE8K9SG"))
        assertTrue(DeviceId.looksLikeId("8T4-796-PDK"))
        assertTrue(DeviceId.looksLikeId("abc12345"))
        assertTrue(DeviceId.looksLikeId("  GHQE8K9SG  "))
    }

    @Test
    fun addressesAndHostnamesAreNotIds() {
        assertFalse(DeviceId.looksLikeId("192.168.1.5"))
        assertFalse(DeviceId.looksLikeId("192.168.1.5:28418"))
        // A plain word must stay a hostname: no digits.
        assertFalse(DeviceId.looksLikeId("myhost"))
        // Underscores and other punctuation are not part of the ID alphabet.
        assertFalse(DeviceId.looksLikeId("a_b"))
        assertFalse(DeviceId.looksLikeId("--"))
        // Too short / too long.
        assertFalse(DeviceId.looksLikeId("AB12"))
        assertFalse(DeviceId.looksLikeId("A1B2C3D4E5F6G7H8I9J0K1L2M3"))
        // A connector URL or IPv6 literal keeps a scheme/colon.
        assertFalse(DeviceId.looksLikeId("https://molink.ssvr.top"))
        assertFalse(DeviceId.looksLikeId("fe80::1"))
    }

    @Test
    fun aBareNumberIsNotAnId() {
        // At least one letter is required, so a port-like number typed into
        // the address field is not sent to the directory.
        assertFalse(DeviceId.looksLikeId("123456"))
    }
}
