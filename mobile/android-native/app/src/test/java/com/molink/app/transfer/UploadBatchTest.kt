package com.molink.app.transfer

import org.junit.Assert.assertEquals
import org.junit.Assert.assertNull
import org.junit.Test

class UploadBatchTest {

    @Test
    fun singleFileSaysNothing() {
        assertNull(UploadBatch.notice(queued = 1, skipped = 0))
    }

    @Test
    fun batchNamesTheCount() {
        assertEquals(
            "已加入 4 个上传任务，按顺序上传。",
            UploadBatch.notice(queued = 4, skipped = 0),
        )
    }

    @Test
    fun unreadableFileIsReported() {
        assertEquals(
            "已加入 3 个上传任务，另有 1 个文件无法读取。",
            UploadBatch.notice(queued = 3, skipped = 1),
        )
    }

    @Test
    fun singleQueuedWithSkipKeepsTheCount() {
        assertEquals(
            "已加入 1 个上传任务，另有 2 个文件无法读取。",
            UploadBatch.notice(queued = 1, skipped = 2),
        )
    }

    @Test
    fun nothingReadableIsItsOwnMessage() {
        assertEquals(
            "选中的 2 个文件都无法读取，请换文件再试。",
            UploadBatch.notice(queued = 0, skipped = 2),
        )
        assertNull(UploadBatch.notice(queued = 0, skipped = 0))
    }

    @Test
    fun batchNamesTheTargetFolder() {
        assertEquals(
            "已加入 3 个上传任务，保存到 pictures。按顺序上传。",
            UploadBatch.notice(queued = 3, skipped = 0, target = "pictures"),
        )
    }

    @Test
    fun targetAndSkipsShareOneLine() {
        assertEquals(
            "已加入 2 个上传任务，保存到 pictures。另有 1 个文件无法读取。",
            UploadBatch.notice(queued = 2, skipped = 1, target = "pictures"),
        )
    }
}
