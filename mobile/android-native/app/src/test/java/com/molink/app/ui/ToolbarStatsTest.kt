package com.molink.app.ui

import org.junit.Assert.assertEquals
import org.junit.Test

class ToolbarStatsTest {

    @Test
    fun resolutionFallsBackToDashUntilTheWelcomeNamesOne() {
        assertEquals("--", ToolbarStats.resolution(0, 0))
        // A half-known size is not a size.
        assertEquals("--", ToolbarStats.resolution(1920, 0))
        assertEquals("1920×1080", ToolbarStats.resolution(1920, 1080))
    }

    @Test
    fun bitrateUsesTheSameUnitsAsTheRestOfTheApp() {
        assertEquals("--", ToolbarStats.bitrate(0))
        assertEquals("--", ToolbarStats.bitrate(-3))
        assertEquals("640KB/s", ToolbarStats.bitrate(640))
        assertEquals("4.0MB/s", ToolbarStats.bitrate(4096))
    }

    @Test
    fun lineAlwaysNamesBothFields() {
        // Tile hosts report no frame rate; the field is dropped rather than
        // printed as `0fps`.
        assertEquals(
            "1920×1080\n4.0MB/s",
            ToolbarStats.line(1920, 1080, 4096, 0),
        )
        assertEquals(
            "1920×1080 · 30fps\n4.0MB/s",
            ToolbarStats.line(1920, 1080, 4096, 30),
        )
        // Before the first frame the line is still there, with two dashes.
        assertEquals("--\n--", ToolbarStats.line(0, 0, 0, 0))
    }
}
