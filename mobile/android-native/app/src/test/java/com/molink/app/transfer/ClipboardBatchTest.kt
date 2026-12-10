package com.molink.app.transfer

import com.molink.app.transfer.ClipboardBatch.Outcome
import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertTrue
import org.junit.Test

/// The clipboard pick is only put on the host once every picked upload has
/// stopped moving: a partial set would paste an incomplete copy while the panel
/// said it worked. These cases cover that rule and the two endings (nothing
/// landed, or some landed).
class ClipboardBatchTest {
    @Test
    fun collectsPathsUntilTheLastFileSettles() {
        val batch = ClipboardBatch(listOf(1L, 2L))
        assertEquals(2, batch.total)
        assertEquals(Outcome.WAITING, batch.settle(1L, "/home/u/moLink/a.bin"))
        assertEquals(1, batch.settled)
        assertTrue(batch.paths.isEmpty() || batch.paths.size == 1)
        assertEquals(Outcome.READY, batch.settle(2L, "/home/u/moLink/b.bin"))
        assertEquals(2, batch.settled)
        assertEquals(listOf("/home/u/moLink/a.bin", "/home/u/moLink/b.bin"), batch.paths)
    }

    @Test
    fun aFailedFileStillReleasesItsSlot() {
        val batch = ClipboardBatch(listOf(7L, 8L))
        assertEquals(Outcome.WAITING, batch.settle(7L, null))
        assertEquals(Outcome.READY, batch.settle(8L, "/tmp/only.bin"))
        assertEquals(listOf("/tmp/only.bin"), batch.paths)
    }

    @Test
    fun aPickWhereNothingLandedIsEmpty() {
        val batch = ClipboardBatch(listOf(3L))
        assertEquals(Outcome.EMPTY, batch.settle(3L, null))
        assertTrue(batch.paths.isEmpty())
    }

    @Test
    fun blankPathsDoNotCountAsUploaded() {
        val batch = ClipboardBatch(listOf(4L, 5L))
        assertEquals(Outcome.WAITING, batch.settle(4L, "  "))
        assertEquals(Outcome.READY, batch.settle(5L, "/tmp/x.bin"))
        assertEquals(listOf("/tmp/x.bin"), batch.paths)
    }

    @Test
    fun foreignAndRepeatedIdsAreIgnored() {
        val batch = ClipboardBatch(listOf(9L))
        assertEquals(Outcome.IGNORED, batch.settle(42L, "/tmp/other.bin"))
        assertEquals(Outcome.READY, batch.settle(9L, "/tmp/mine.bin"))
        assertEquals(Outcome.IGNORED, batch.settle(9L, "/tmp/mine.bin"))
        assertFalse(batch.owns(42L))
        assertTrue(batch.owns(9L))
    }

    @Test
    fun hostRefusalsGetAPlainSentence() {
        assertEquals(
            "主机没有可用的文件剪贴板（例如没有图形会话），文件已保存在主机上，但无法粘贴。",
            ClipboardBatch.failureText("the host clipboard does not support file lists"),
        )
        assertEquals(
            "主机没有找到刚上传的文件，没能放进剪贴板。",
            ClipboardBatch.failureText("no valid files to copy"),
        )
        assertEquals(
            "主机没能把文件放进剪贴板。",
            ClipboardBatch.failureText(""),
        )
        assertEquals(
            "主机没能把文件放进剪贴板，请稍后在主机上重试。",
            ClipboardBatch.failureText("something else"),
        )
    }
}
