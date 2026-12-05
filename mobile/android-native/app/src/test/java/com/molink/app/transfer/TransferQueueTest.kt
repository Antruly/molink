package com.molink.app.transfer

import org.junit.Assert.assertEquals
import org.junit.Test

class TransferQueueTest {

    private fun task(id: Long, status: TransferStatus) = TransferTask(
        id = id,
        kind = TransferKind.UPLOAD,
        name = "u$id.bin",
        size = 1024,
        done = 0,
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
