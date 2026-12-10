package com.molink.app.net

import org.junit.Assert.assertEquals
import org.junit.Assert.assertTrue
import org.junit.Test

/// The network policy is pure, so it is pinned here: a Wi-Fi session gets the
/// host's `hd` plan, a cellular session gets a smaller custom plan, and a tier
/// the user picked by hand is not silently changed by the transport.
class QualityPresetsTest {
    @Test
    fun autoOnWifiResolvesToHd() {
        val plan = planFor(QualityTier.AUTO, NetworkKind.WIFI)
        assertEquals("hd", plan.preset)
        assertEquals(45, plan.fps)
        assertEquals(0, plan.bitrateKbps)
        assertEquals("420", plan.chroma)
    }

    @Test
    fun autoOnEthernetResolvesToHd() {
        val plan = planFor(QualityTier.AUTO, NetworkKind.ETHERNET)
        assertEquals("hd", plan.preset)
        assertEquals(45, plan.fps)
    }

    @Test
    fun autoOnCellularCapsBitrate() {
        val plan = planFor(QualityTier.AUTO, NetworkKind.CELLULAR)
        assertEquals("custom", plan.preset)
        assertEquals(24, plan.fps)
        assertEquals(2500, plan.bitrateKbps)
        assertEquals("cbr", plan.rateMode)
        assertEquals("420", plan.chroma)
    }

    @Test
    fun autoWithoutNetworkFallsBackToBalanced() {
        assertEquals("balanced", planFor(QualityTier.AUTO, NetworkKind.NONE).preset)
        assertEquals("balanced", planFor(QualityTier.AUTO, NetworkKind.OTHER).preset)
    }

    @Test
    fun pinnedTierIsNotChangedByTheNetwork() {
        // A deliberate "高清" on a phone plan is the user's call; the picker
        // shows the network, it does not override the choice.
        val wifi = planFor(QualityTier.HD, NetworkKind.WIFI)
        val cellular = planFor(QualityTier.HD, NetworkKind.CELLULAR)
        assertEquals(wifi, cellular)
        assertEquals("hd", cellular.preset)
    }

    @Test
    fun truecolorStaysOnThePixelExactTilePath() {
        val plan = planFor(QualityTier.TRUECOLOR, NetworkKind.WIFI)
        assertEquals("truecolor", plan.preset)
        assertEquals("bgra", plan.format)
        assertEquals("444", plan.chroma)
        assertEquals("cq", plan.rateMode)
    }

    @Test
    fun everyPlanFieldIsResolved() {
        // The wire message is built from exactly these fields and the host
        // acknowledges them on device; nothing here may be left empty for the
        // host to guess.
        for (tier in QualityTier.entries) {
            for (network in NetworkKind.entries) {
                val plan = planFor(tier, network)
                assertTrue("format for $tier/$network", plan.format.isNotEmpty())
                assertTrue("chroma for $tier/$network", plan.chroma.isNotEmpty())
                assertTrue("rate mode for $tier/$network", plan.rateMode.isNotEmpty())
                assertEquals("auto", plan.codec)
            }
        }
    }

    @Test
    fun everyTierHasAValidWireNameAndPlan() {
        for (tier in QualityTier.entries) {
            assertEquals(tier, QualityTier.fromWire(tier.wire))
            assertTrue(tier.label.isNotEmpty())
            for (network in NetworkKind.entries) {
                val plan = planFor(tier, network)
                assertTrue(plan.preset.isNotEmpty())
                assertTrue(plan.fps in 1..60)
                assertTrue(plan.bitrateKbps >= 0)
            }
        }
    }

    @Test
    fun backOntoTheStreamAsksForAKeyframe() {
        // 无损 was showing a tile, then the user picks 高清: the decoder has no
        // chain for the restarted encoder, so the client asks at the ack
        // instead of waiting for the host's next scheduled keyframe.
        assertTrue(presetNeedsKeyframe("preset", onStreamPath = false, hasPicture = true, watching = true))
    }

    @Test
    fun aStreamThatIsAlreadyRunningNeedsNoAsk() {
        // hd -> balanced stays on the stream; the host's encoder restart
        // carries its own keyframe and an extra ask would be noise.
        assertTrue(!presetNeedsKeyframe("preset", onStreamPath = true, hasPicture = true, watching = true))
    }

    @Test
    fun movingToTheTilePathNeverAsksForAStreamKeyframe() {
        assertTrue(!presetNeedsKeyframe("bgra", onStreamPath = true, hasPicture = true, watching = true))
        assertTrue(!presetNeedsKeyframe("bgra", onStreamPath = false, hasPicture = true, watching = true))
    }

    @Test
    fun theFirstPlanOfASessionDoesNotAsk() {
        // Nothing is on screen yet on connect, so the host's own first
        // keyframe is the right one; a second request would race it.
        assertTrue(!presetNeedsKeyframe("preset", onStreamPath = false, hasPicture = false, watching = true))
    }

    @Test
    fun aHiddenSessionIsNotWokenForAKeyframe() {
        // Home page / another app / lock screen: the lease is off, and the
        // surface re-attach on return does the asking.
        assertTrue(!presetNeedsKeyframe("preset", onStreamPath = false, hasPicture = true, watching = false))
    }
}
