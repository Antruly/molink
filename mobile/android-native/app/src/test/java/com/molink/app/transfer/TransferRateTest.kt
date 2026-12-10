package com.molink.app.transfer

import org.junit.Assert.assertEquals
import org.junit.Test

class TransferRateTest {

    private val mb = 1L shl 20
    private val sample = TransferRate.Sample(atMs = 0L, done = 0L)

    @Test
    fun `rate is bytes over the time between two readings`() {
        // 1 MiB in one second.
        assertEquals(
            mb,
            TransferRate.bytesPerSecond(sample, TransferRate.Sample(1000L, mb)),
        )
        // 4 KiB in 50 ms is 80 KiB/s.
        assertEquals(
            80L * 1024L,
            TransferRate.bytesPerSecond(
                TransferRate.Sample(1000L, 0L),
                TransferRate.Sample(1050L, 4096L),
            ),
        )
    }

    @Test
    fun `no time or no bytes means no rate`() {
        val at = TransferRate.Sample(500L, 10L)
        assertEquals(0L, TransferRate.bytesPerSecond(at, at))
        assertEquals(0L, TransferRate.bytesPerSecond(at, TransferRate.Sample(900L, 10L)))
        // A retry rewinds the counter; that is not negative traffic.
        assertEquals(0L, TransferRate.bytesPerSecond(at, TransferRate.Sample(900L, 4L)))
    }

    @Test
    fun `a new reading is blended into the speed already on screen`() {
        // Nothing on screen yet: take the reading as-is.
        assertEquals(2000L, TransferRate.smoothed(0L, 2000L))
        // A spike is damped to a quarter instead of jumping.
        assertEquals(2000L, TransferRate.smoothed(2000L, 2000L))
        assertEquals(2000L + (4000L - 2000L) / 4, TransferRate.smoothed(2000L, 4000L))
        // A tick with no movement lets the number decay rather than freeze.
        assertEquals(1500L, TransferRate.smoothed(2000L, 0L))
        assertEquals(0L, TransferRate.smoothed(0L, 0L))
    }

    @Test
    fun `time left is rounded up so it never says zero while bytes remain`() {
        // 45 MB left at 1 MiB/s.
        assertEquals(45L, TransferRate.etaSeconds(50L * mb, 5L * mb, mb))
        // 10 bytes at 6 B/s is 1.67 s, not 1 s.
        assertEquals(2L, TransferRate.etaSeconds(10L, 0L, 6L))
        assertEquals(0L, TransferRate.etaSeconds(10L, 10L, 6L))
    }

    @Test
    fun `unknown size or speed has no time left`() {
        assertEquals(-1L, TransferRate.etaSeconds(0L, 0L, mb))
        assertEquals(-1L, TransferRate.etaSeconds(50L * mb, 0L, 0L))
        assertEquals("", TransferRate.etaLabel(-1L))
    }

    @Test
    fun `speed label uses the same units as the byte counts`() {
        assertEquals("", TransferRate.speedLabel(0L))
        assertEquals("512 B/s", TransferRate.speedLabel(512L))
        assertEquals("512 KB/s", TransferRate.speedLabel(512L * 1024L))
        assertEquals("1.2 MB/s", TransferRate.speedLabel(1229L * 1024L))
        assertEquals("1.5 GB/s", TransferRate.speedLabel(3L * (1L shl 30) / 2L))
    }

    @Test
    fun `time-left label reads as a phone would say it`() {
        assertEquals("剩余 12秒", TransferRate.etaLabel(12L))
        assertEquals("剩余 1分05秒", TransferRate.etaLabel(65L))
        assertEquals("剩余 59分59秒", TransferRate.etaLabel(3599L))
        assertEquals("剩余 1小时02分", TransferRate.etaLabel(3723L))
    }
}
