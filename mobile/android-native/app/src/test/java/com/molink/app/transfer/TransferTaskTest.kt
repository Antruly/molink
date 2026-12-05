package com.molink.app.transfer

import org.junit.Assert.assertFalse
import org.junit.Assert.assertTrue
import org.junit.Test

class TransferTaskTest {

    private fun task(status: TransferStatus) = TransferTask(
        id = 1,
        kind = TransferKind.DOWNLOAD,
        name = "a.bin",
        size = 100,
        done = 0,
        status = status,
    )

    @Test
    fun `only a failure offers retry`() {
        assertTrue(task(TransferStatus.FAILED).retryable)
        assertFalse(task(TransferStatus.QUEUED).retryable)
        assertFalse(task(TransferStatus.RUNNING).retryable)
        assertFalse(task(TransferStatus.DONE).retryable)
        assertFalse(task(TransferStatus.CANCELLED).retryable)
    }

    @Test
    fun `a failed row still reports the bytes it had`() {
        val failed = task(TransferStatus.FAILED).copy(done = 50)
        assertFalse(failed.active)
        assertTrue(failed.retryable)
        assertTrue(failed.done == 50L)
    }
}
