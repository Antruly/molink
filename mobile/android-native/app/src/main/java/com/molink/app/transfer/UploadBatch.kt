package com.molink.app.transfer

/// Wording for a multi-file upload. Picking five files and queueing them one
/// by one must say how many actually entered the queue: a file whose size the
/// picker cannot report is skipped silently otherwise, and the user counts
/// rows that never appeared.
object UploadBatch {

    /// @p queued files entered the queue, @p skipped were unreadable.
    /// Returns null when there is nothing worth saying (one file, no skips):
    /// the single row in the queue already tells the story.
    fun notice(queued: Int, skipped: Int): String? = when {
        queued <= 0 && skipped <= 0 -> null
        queued <= 0 -> "选中的 $skipped 个文件都无法读取，请换文件再试。"
        skipped <= 0 && queued == 1 -> null
        skipped <= 0 -> "已加入 $queued 个上传任务，按顺序上传。"
        queued == 1 -> "已加入 1 个上传任务，另有 $skipped 个文件无法读取。"
        else -> "已加入 $queued 个上传任务，另有 $skipped 个文件无法读取。"
    }
}
