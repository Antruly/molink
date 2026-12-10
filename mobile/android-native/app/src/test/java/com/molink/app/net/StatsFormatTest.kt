package com.molink.app.net

import org.junit.Assert.assertEquals
import org.junit.Test

class StatsFormatTest {

    @Test
    fun `kilobytes stay kilobytes below one megabyte per second`() {
        assertEquals("0KB/s", formatThroughput(0))
        assertEquals("512KB/s", formatThroughput(512))
        assertEquals("1023KB/s", formatThroughput(1023))
    }

    @Test
    fun `megabyte rates keep one decimal so the line never jumps width`() {
        assertEquals("1.0MB/s", formatThroughput(1024))
        assertEquals("4.0MB/s", formatThroughput(4124))
        assertEquals("180.0MB/s", formatThroughput(184_320))
    }

    @Test
    fun `live line shows the picture size and throughput`() {
        assertEquals("1920×1080 · 4.0MB/s", formatLiveStats(1920, 1080, 4124))
        assertEquals("2560×1440 · 512KB/s", formatLiveStats(2560, 1440, 512))
    }

    @Test
    fun `missing size or throughput reads as a dash instead of zero`() {
        // No welcome yet: the size is unknown but the socket may still be up.
        assertEquals("-- · 512KB/s", formatLiveStats(0, 0, 512))
        // A connected session between frames sends nothing for that second.
        assertEquals("1920×1080 · --", formatLiveStats(1920, 1080, 0))
        assertEquals("-- · --", formatLiveStats(0, 0, 0))
        // Half a size is not a size.
        assertEquals("-- · 9KB/s", formatLiveStats(1920, 0, 9))
    }
}
