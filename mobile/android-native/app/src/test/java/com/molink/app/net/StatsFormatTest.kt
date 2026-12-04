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
}
