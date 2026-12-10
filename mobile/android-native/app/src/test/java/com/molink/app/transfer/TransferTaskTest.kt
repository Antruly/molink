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

    @Test
    fun `only a finished download with a local file offers open`() {
        val done = task(TransferStatus.DONE).copy(openUri = "content://media/1")
        assertTrue(done.openable)
        // A done row without a URI (legacy sink that could not build one, or
        // a row restored without its file) must not show a dead button.
        assertFalse(task(TransferStatus.DONE).openable)
        // Uploads are not on this phone; there is nothing to open.
        assertFalse(done.copy(kind = TransferKind.UPLOAD).openable)
        // A failed download left a .part at best.
        assertFalse(done.copy(status = TransferStatus.FAILED).openable)
        assertFalse(done.copy(status = TransferStatus.CANCELLED).openable)
    }
}
