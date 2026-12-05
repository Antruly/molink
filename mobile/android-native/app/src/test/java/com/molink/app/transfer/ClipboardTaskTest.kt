package com.molink.app.transfer

import com.molink.app.net.HostClipboardFile
import org.junit.Assert.assertEquals
import org.junit.Assert.assertNull
import org.junit.Test

class ClipboardTaskTest {

    private fun task(
        id: Long,
        name: String,
        size: Long,
        status: TransferStatus,
        sourceId: Int,
    ) = TransferTask(
        id = id,
        kind = TransferKind.DOWNLOAD,
        name = name,
        size = size,
        done = size,
        status = status,
        sourceId = sourceId,
    )

    @Test
    fun `an old finished task with the same clipboard id does not claim a new file`() {
        val tasks = listOf(task(1, "clip-3mb.bin", 3145728, TransferStatus.DONE, sourceId = 1))
        val file = HostClipboardFile(id = 1, name = "clip-big.bin", size = 209715200)
        assertNull(clipboardTaskFor(file, tasks))
    }

    @Test
    fun `the running task for this file is found by id and name`() {
        val tasks = listOf(task(4, "clip-big.bin", 209715200, TransferStatus.RUNNING, sourceId = 1))
        val file = HostClipboardFile(id = 1, name = "clip-big.bin", size = 209715200)
        assertEquals(4L, clipboardTaskFor(file, tasks)?.id)
    }

    @Test
    fun `a duplicate saved name still matches its source`() {
        val tasks = listOf(task(5, "clip-big (1).bin", 209715200, TransferStatus.DONE, sourceId = 2))
        val file = HostClipboardFile(id = 2, name = "clip-big.bin", size = 209715200)
        assertEquals(5L, clipboardTaskFor(file, tasks)?.id)
    }

    @Test
    fun `a finished task of the same name but another size is not this file`() {
        val tasks = listOf(task(6, "notes.txt", 20, TransferStatus.DONE, sourceId = 3))
        val file = HostClipboardFile(id = 3, name = "notes.txt", size = 40)
        assertNull(clipboardTaskFor(file, tasks))
    }

    @Test
    fun `a failed task of the same name but another size must not become the retry`() {
        val tasks = listOf(task(9, "notes.txt", 20, TransferStatus.FAILED, sourceId = 3))
        val file = HostClipboardFile(id = 3, name = "notes.txt", size = 40)
        assertNull(clipboardTaskFor(file, tasks))
    }

    @Test
    fun `the newest task wins when a file was taken twice`() {
        val tasks = listOf(
            task(7, "a.bin", 10, TransferStatus.FAILED, sourceId = 1),
            task(8, "a (1).bin", 10, TransferStatus.DONE, sourceId = 1),
        )
        val file = HostClipboardFile(id = 1, name = "a.bin", size = 10)
        assertEquals(8L, clipboardTaskFor(file, tasks)?.id)
    }

    @Test
    fun `duplicate suffixes collapse to the same base name`() {
        assertEquals("a.bin", baseName("a (1).bin"))
        assertEquals("a.bin", baseName("a.bin"))
        assertEquals("report final.pdf", baseName("report final.pdf"))
        assertEquals("noext", baseName("noext"))
    }
}
