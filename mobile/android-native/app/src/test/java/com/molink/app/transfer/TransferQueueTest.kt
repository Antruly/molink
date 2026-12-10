package com.molink.app.transfer

import org.junit.Assert.assertEquals
import org.junit.Test

class TransferQueueTest {

    private fun task(
        id: Long,
        status: TransferStatus,
        kind: TransferKind = TransferKind.UPLOAD,
        name: String = "u$id.bin",
        size: Long = 1024,
        done: Long = 0,
    ) = TransferTask(
        id = id,
        kind = kind,
        name = name,
        size = size,
        done = done,
        status = status,
    )

    @Test
    fun singleRunningRowHasNoWaitingCount() {
        assertEquals(
            "传输任务 · 1 · 进行中 1",
            TransferQueue.header(listOf(task(1, TransferStatus.RUNNING))),
        )
    }

    @Test
    fun batchCountsRunningAndWaitingApart() {
        assertEquals(
            "传输任务 · 6 · 进行中 1 · 等待 2",
            TransferQueue.header(
                listOf(
                    task(1, TransferStatus.RUNNING),
                    task(2, TransferStatus.QUEUED),
                    task(3, TransferStatus.QUEUED),
                    task(4, TransferStatus.DONE),
                    task(5, TransferStatus.DONE),
                    task(6, TransferStatus.FAILED),
                ),
            ),
        )
    }

    @Test
    fun finishedRowsOnlyGiveTheTotal() {
        assertEquals(
            "传输任务 · 2",
            TransferQueue.header(
                listOf(task(1, TransferStatus.DONE), task(2, TransferStatus.CANCELLED)),
            ),
        )
    }

    @Test
    fun activeCountIgnoresFinishedRows() {
        val tasks = listOf(
            task(1, TransferStatus.RUNNING),
            task(2, TransferStatus.QUEUED),
            task(3, TransferStatus.QUEUED),
            task(4, TransferStatus.DONE),
            task(5, TransferStatus.FAILED),
            task(6, TransferStatus.CANCELLED),
        )
        assertEquals(3, TransferQueue.activeCount(tasks))
        assertEquals(0, TransferQueue.activeCount(listOf(task(7, TransferStatus.DONE))))
    }

    @Test
    fun cardLineNamesTheRunningDownloadAndItsProgress() {
        val line = TransferQueue.cardLine(
            listOf(
                task(
                    1,
                    TransferStatus.RUNNING,
                    kind = TransferKind.DOWNLOAD,
                    name = "big.bin",
                    size = 20_000,
                    done = 9_000,
                ),
            ),
        )
        assertEquals("下载中 · 45% · big.bin", line?.text)
        assertEquals(false, line?.failed)
    }

    @Test
    fun cardLineCountsTheWaitingRowsBehindTheRunningOne() {
        val line = TransferQueue.cardLine(
            listOf(
                task(1, TransferStatus.RUNNING, size = 4_000, done = 1_000),
                task(2, TransferStatus.QUEUED, size = 4_000),
                task(3, TransferStatus.QUEUED, size = 4_000),
            ),
        )
        assertEquals("上传中 · 25% · u1.bin · 等待 2 个", line?.text)
        assertEquals(false, line?.failed)
    }

    @Test
    fun cardLineAveragesOnlyTheRunningRows() {
        val line = TransferQueue.cardLine(
            listOf(
                task(1, TransferStatus.RUNNING, kind = TransferKind.DOWNLOAD, size = 10_000, done = 5_000),
                task(2, TransferStatus.RUNNING, kind = TransferKind.DOWNLOAD, size = 10_000, done = 5_000),
                task(3, TransferStatus.QUEUED, size = 10_000),
            ),
        )
        assertEquals("传输中 2 个 · 50% · 等待 1 个", line?.text)
    }

    @Test
    fun cardLineShowsAQueueBeforeItStarts() {
        val line = TransferQueue.cardLine(
            listOf(task(1, TransferStatus.QUEUED), task(2, TransferStatus.QUEUED)),
        )
        assertEquals("传输排队中 2 个", line?.text)
        assertEquals(false, line?.failed)
    }

    @Test
    fun cardLineKeepsAFailedRowReachable() {
        val line = TransferQueue.cardLine(
            listOf(
                task(1, TransferStatus.FAILED),
                task(2, TransferStatus.DONE),
                task(3, TransferStatus.CANCELLED),
            ),
        )
        assertEquals("1 个传输失败 · 点此查看", line?.text)
        assertEquals(true, line?.failed)
    }

    @Test
    fun cardLineIsSilentForFinishedRowsOnly() {
        assertEquals(
            null,
            TransferQueue.cardLine(
                listOf(task(1, TransferStatus.DONE), task(2, TransferStatus.CANCELLED)),
            ),
        )
        assertEquals(null, TransferQueue.cardLine(emptyList()))
    }

    @Test
    fun cardLineOmitsProgressWhenTheHostGaveNoSize() {
        val line = TransferQueue.cardLine(
            listOf(task(1, TransferStatus.RUNNING, kind = TransferKind.DOWNLOAD, size = 0, done = 0)),
        )
        assertEquals("下载中 · u1.bin", line?.text)
    }

    @Test
    fun cancelSummarySeparatesRunningFromWaiting() {
        assertEquals(
            "将停止正在进行的传输，并取消排队的 2 个；未下载完的部分会被删除。",
            TransferQueue.cancelSummary(
                listOf(
                    task(1, TransferStatus.RUNNING),
                    task(2, TransferStatus.QUEUED),
                    task(3, TransferStatus.QUEUED),
                ),
            ),
        )
        assertEquals(
            "将停止正在进行的传输，未下载完的部分会被删除。",
            TransferQueue.cancelSummary(listOf(task(1, TransferStatus.RUNNING))),
        )
        assertEquals(
            "将取消排队的 4 个传输，还没有开始传任何数据。",
            TransferQueue.cancelSummary(
                listOf(TransferStatus.QUEUED, TransferStatus.QUEUED, TransferStatus.QUEUED, TransferStatus.QUEUED)
                    .mapIndexed { i, s -> task(i + 1L, s) },
            ),
        )
        assertEquals(
            "将取消排队中的传输，还没有开始传任何数据。",
            TransferQueue.cancelSummary(listOf(task(1, TransferStatus.QUEUED))),
        )
    }
}
