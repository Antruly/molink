package com.molink.app.transfer

/// Wording for a multi-file upload. Picking five files and queueing them one
/// by one must say how many actually entered the queue: a file whose size the
/// picker cannot report is skipped silently otherwise, and the user counts
/// rows that never appeared.
object UploadBatch {

    /// @p queued files entered the queue, @p skipped were unreadable, and
    /// @p target names the host folder they will land in (empty when the host
    /// picks its own per-day folder).
    /// Returns null when there is nothing worth saying (one file, no skips):
    /// the single row in the queue already tells the story.
    fun notice(queued: Int, skipped: Int, target: String = ""): String? {
        val where = if (target.isBlank()) "" else "保存到 $target。"
        return when {
            queued <= 0 && skipped <= 0 -> null
            queued <= 0 -> "选中的 $skipped 个文件都无法读取，请换文件再试。"
            skipped <= 0 && queued == 1 -> null
            skipped <= 0 -> "已加入 $queued 个上传任务，${where}按顺序上传。"
            queued == 1 -> "已加入 1 个上传任务，${where}另有 $skipped 个文件无法读取。"
            else -> "已加入 $queued 个上传任务，${where}另有 $skipped 个文件无法读取。"
        }
    }
}
