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
}
