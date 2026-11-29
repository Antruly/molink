package com.molink.remote

import org.junit.Assert.assertFalse
import org.junit.Assert.assertTrue
import org.junit.Test

class VersionTest {

    @Test
    fun newerPatchMinorAndMajorAreNewer() {
        assertTrue(Version.isNewer("0.12.36", "0.12.35"))
        assertTrue(Version.isNewer("0.13.0", "0.12.99"))
        assertTrue(Version.isNewer("1.0.0", "0.99.99"))
    }

    @Test
    fun equalAndOlderVersionsAreNotNewer() {
        assertFalse(Version.isNewer("0.12.35", "0.12.35"))
        assertFalse(Version.isNewer("0.12.34", "0.12.35"))
        assertFalse(Version.isNewer("0.12", "0.12.0"))
    }

    @Test
    fun leadingVAndMissingComponentsAreAccepted() {
        assertTrue(Version.isNewer("v0.12.36", "0.12.35"))
        assertFalse(Version.isNewer("v0.12.35", "0.12.35"))
        assertTrue(Version.isNewer("0.13", "0.12.35"))
    }

    @Test
    fun preReleaseIsOlderThanTheRelease() {
        assertFalse(Version.isNewer("0.12.36-rc1", "0.12.36"))
        assertTrue(Version.isNewer("0.12.36", "0.12.36-rc1"))
    }
}
