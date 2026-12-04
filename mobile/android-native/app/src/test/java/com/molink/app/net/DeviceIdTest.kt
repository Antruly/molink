package com.molink.app.net

import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertNull
import org.junit.Assert.assertTrue
import org.junit.Test

/// The home page must send a pasted ID to the directory and a typed hostname
/// to DNS; the two paths fail with completely different messages.
class DeviceIdTest {
    @Test
    fun groupedIdIsNormalised() {
        assertEquals("F2WKSE44Y", DeviceId.normalize("F2W-KSE-44Y"))
        assertEquals("F2WKSE44Y", DeviceId.normalize(" f2w kse 44y "))
        assertEquals("F2WKSE44Y", DeviceId.normalize("f2w_kse_44y"))
    }

    @Test
    fun displayRegroupsNineCharacters() {
        assertEquals("F2W-KSE-44Y", DeviceId.display("F2WKSE44Y"))
        assertEquals("短", DeviceId.display("短"))
    }

    @Test
    fun idsAreDetectedWithOrWithoutDashes() {
        assertTrue(DeviceId.looksLikeId("F2W-KSE-44Y"))
        assertTrue(DeviceId.looksLikeId("f2w-kse-44y"))
        assertTrue(DeviceId.looksLikeId("F2WKSE44Y"))
        // Digits alone are still a legal ID and must not fall through to DNS.
        assertTrue(DeviceId.looksLikeId("234567892"))
    }

    @Test
    fun addressesAndHostnamesAreNotIds() {
        assertFalse(DeviceId.looksLikeId("192.168.1.10"))
        assertFalse(DeviceId.looksLikeId("192.168.1.10:28418"))
        assertFalse(DeviceId.looksLikeId("[::1]:28418"))
        // A plain lowercase DNS name is more likely a hostname than an ID, and
        // an ID is always shown uppercase or grouped.
        assertFalse(DeviceId.looksLikeId("localhost"))
        assertFalse(DeviceId.looksLikeId("myhost"))
    }

    @Test
    fun ambiguousGlyphsAreNotIds() {
        // I, L, O, 0 and 1 never appear in an issued ID.
        assertNull(DeviceId.normalize("F2W-KSE-44O"))
        assertNull(DeviceId.normalize("F2W-KSE-440"))
        assertNull(DeviceId.normalize("LOCALHOST"))
        assertFalse(DeviceId.looksLikeId("F2W-KSE-44O"))
    }

    @Test
    fun wrongLengthIsRejected() {
        assertNull(DeviceId.normalize("F2W-KSE-44"))
        assertNull(DeviceId.normalize("F2WKSE44Y2"))
        assertNull(DeviceId.normalize(""))
    }
}
