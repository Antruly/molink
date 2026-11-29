package com.molink.remote

import org.junit.Assert.assertFalse
import org.junit.Assert.assertTrue
import org.junit.Test

/**
 * The comparator decides "is this release newer than the one I run".
 * The cases stay on versions that never ship (1.2.x) on purpose: the release
 * script rewrites every literal of the current version across the tree, so a
 * test pinned to the current version turns red on every bump.
 */
class VersionTest {

    @Test
    fun newerPatchMinorAndMajorAreNewer() {
        assertTrue(Version.isNewer("1.2.4", "1.2.3"))
        assertTrue(Version.isNewer("1.3.0", "1.2.99"))
        assertTrue(Version.isNewer("2.0.0", "1.99.99"))
    }

    @Test
    fun equalAndOlderVersionsAreNotNewer() {
        assertFalse(Version.isNewer("1.2.3", "1.2.3"))
        assertFalse(Version.isNewer("1.2.2", "1.2.3"))
        assertFalse(Version.isNewer("1.2", "1.2.0"))
    }

    @Test
    fun leadingVAndMissingComponentsAreAccepted() {
        assertTrue(Version.isNewer("v1.2.4", "1.2.3"))
        assertFalse(Version.isNewer("v1.2.3", "1.2.3"))
        assertTrue(Version.isNewer("1.3", "1.2.3"))
    }

    @Test
    fun preReleaseIsOlderThanTheRelease() {
        assertFalse(Version.isNewer("1.2.3-rc1", "1.2.3"))
        assertTrue(Version.isNewer("1.2.3", "1.2.3-rc1"))
    }
}
