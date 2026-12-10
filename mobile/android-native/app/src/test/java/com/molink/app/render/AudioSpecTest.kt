package com.molink.app.render

import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertTrue
import org.junit.Test

class AudioSpecTest {
    @Test
    fun hostFormatIsPlayable() {
        // What the core's audio hub reports for a normal desktop mix.
        val spec = AudioSpec(48_000, 2, 16)
        assertTrue(spec.supported)
        assertEquals(4, spec.bytesPerFrame)
        assertEquals(192_000, spec.bytesPerSecond)
        assertEquals("48000 Hz · 立体声", spec.label())
    }

    @Test
    fun monoIsPlayable() {
        val spec = AudioSpec(44_100, 1, 16)
        assertTrue(spec.supported)
        assertEquals(2, spec.bytesPerFrame)
        assertEquals("44100 Hz · 单声道", spec.label())
    }

    @Test
    fun otherBitDepthIsRefused() {
        // AudioTrack is built in 16-bit mode; a 24-bit host would play noise.
        assertFalse(AudioSpec(48_000, 2, 24).supported)
        assertFalse(AudioSpec(48_000, 2, 8).supported)
    }

    @Test
    fun moreThanTwoChannelsIsRefused() {
        // The host mixes to stereo today; a 5.1 announcement must not be
        // reshaped into stereo by dropping channels.
        assertFalse(AudioSpec(48_000, 6, 16).supported)
    }

    @Test
    fun sillyRatesAreRefused() {
        assertFalse(AudioSpec(0, 2, 16).supported)
        assertFalse(AudioSpec(1_000, 2, 16).supported)
        assertFalse(AudioSpec(400_000, 2, 16).supported)
    }
}
