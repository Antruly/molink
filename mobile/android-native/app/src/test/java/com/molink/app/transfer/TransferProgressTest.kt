package com.molink.app.transfer

import org.junit.Assert.assertEquals
import org.junit.Assert.assertNull
import org.junit.Assert.assertTrue
import org.junit.Test

class TransferProgressTest {

    private fun task(
        id: Long,
        status: TransferStatus,
        kind: TransferKind = TransferKind.DOWNLOAD,
        name: String = "f$id.bin",
        size: Long = 40L shl 20,
        done: Long = 0,
        rate: Long = 0,
    ) = TransferTask(
        id = id,
        kind = kind,
        name = name,
        size = size,
        done = done,
        status = status,
        rateBps = rate,
    )

    @Test
    fun nothingMovingHasNoRow() {
        assertNull(TransferProgress.line(emptyList()))
        assertNull(TransferProgress.line(listOf(task(1, TransferStatus.DONE), task(2, TransferStatus.FAILED))))
        assertNull(TransferProgress.line(listOf(task(1, TransferStatus.CANCELLED))))
    }

    @Test
    fun runningDownloadNamesTheFileAndTheProgress() {
        val line = TransferProgress.line(
            listOf(task(1, TransferStatus.RUNNING, name = "big.bin", size = 40L shl 20, done = 18L shl 20)),
        )!!
        assertEquals("正在下载 45% · big.bin", line.title)
        assertEquals("45% · 18.0 MB/40.0 MB", line.text)
        assertEquals(45, line.percent)
        assertEquals(false, line.indeterminate)
    }

    @Test
    fun speedAndTimeLeftAppearOnceMeasured() {
        val line = TransferProgress.line(
            listOf(
                task(
                    1,
                    TransferStatus.RUNNING,
                    kind = TransferKind.UPLOAD,
                    name = "u.bin",
                    size = 20L shl 20,
                    done = 4L shl 20,
                    rate = 2L shl 20,
                ),
            ),
        )!!
        assertEquals("正在上传 20% · u.bin", line.title)
        assertTrue(line.text, line.text.startsWith("20% · 4.0 MB/20.0 MB · 2.0 MB/s"))
        assertTrue(line.text, line.text.contains("剩余"))
        assertEquals(20, line.percent)
    }

    @Test
    fun queuedOnlyIsIndeterminateInsteadOfZeroPercent() {
        val line = TransferProgress.line(
            listOf(task(1, TransferStatus.QUEUED), task(2, TransferStatus.QUEUED)),
        )!!
        assertEquals("传输排队中 2 个", line.title)
        assertTrue(line.indeterminate)
    }

    @Test
    fun waitingCountRidesAlongWithTheRunningRow() {
        val line = TransferProgress.line(
            listOf(
                task(1, TransferStatus.RUNNING, name = "a.bin", size = 10L shl 20, done = 1L shl 20, rate = 1L shl 20),
                task(2, TransferStatus.QUEUED),
                task(3, TransferStatus.QUEUED),
            ),
        )!!
        assertEquals("正在下载 10% · a.bin", line.title)
        assertTrue(line.text, line.text.endsWith("又排了 2 个"))
        assertEquals(10, line.percent)
    }

    @Test
    fun severalRunningRowsSumTheirProgress() {
        val line = TransferProgress.line(
            listOf(
                task(1, TransferStatus.RUNNING, size = 100L, done = 100L),
                task(2, TransferStatus.RUNNING, size = 100L, done = 0L),
            ),
        )!!
        assertEquals("正在传输 2 个文件 · 50%", line.title)
        assertEquals(50, line.percent)
        assertEquals("整体 50%", line.text)
    }

    @Test
    fun unknownSizeDoesNotDivideByZero() {
        val line = TransferProgress.line(
            listOf(task(1, TransferStatus.RUNNING, size = 0, done = 0)),
        )!!
        assertEquals(0, line.percent)
        assertEquals("0% · 0 B/0 B", line.text)
    }
}
