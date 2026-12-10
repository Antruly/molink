package com.molink.app.transfer

/// One line on the home page's session card while that session has file work
/// the user cannot see: the queue lives in the file browser, and after leaving
/// it a running download or a failed one would otherwise be invisible until a
/// notification arrives at the end.
data class TransferCardLine(val text: String, val failed: Boolean)

/// Header wording for the transfer queue box. A batch upload puts several
/// rows in the queue at once and only one of them can run, so "进行中 N"
/// must not count the waiting rows: the rows themselves already say 排队中.
object TransferQueue {

    fun header(tasks: List<TransferTask>): String = buildString {
        append("传输任务 · ${tasks.size}")
        val running = tasks.count { it.status == TransferStatus.RUNNING }
        val waiting = tasks.count { it.status == TransferStatus.QUEUED }
        if (running > 0) append(" · 进行中 $running")
        if (waiting > 0) append(" · 等待 $waiting")
    }

    /// What the home page's session card should say about this queue, or null
    /// when there is nothing to say (no file work, or only finished/cleared
    /// rows). The card is the only place the user sees a transfer after they
    /// leave the file browser, so a running row carries its own progress and a
    /// failed one is still offered a way back to the panel.
    fun cardLine(tasks: List<TransferTask>): TransferCardLine? {
        val running = tasks.filter { it.status == TransferStatus.RUNNING }
        val waiting = tasks.count { it.status == TransferStatus.QUEUED }
        val failed = tasks.count { it.status == TransferStatus.FAILED }
        if (running.isNotEmpty()) {
            // Progress of the rows that are actually moving: a queued row has
            // done=0 and a full size, and averaging it in would make a batch
            // look stuck at the start.
            val total = running.sumOf { it.size }
            val done = running.sumOf { it.done.coerceIn(0L, it.size.coerceAtLeast(0L)) }
            val percent = if (total > 0L) " · ${(done * 100 / total).toInt()}%" else ""
            val what = if (running.size == 1) {
                val task = running.first()
                val verb = if (task.kind == TransferKind.DOWNLOAD) "下载中" else "上传中"
                // Percentage before the name: a long file name is ellipsized,
                // the progress must survive the cut.
                "$verb$percent · ${task.name}"
            } else {
                "传输中 ${running.size} 个$percent"
            }
            val queue = if (waiting > 0) " · 等待 $waiting 个" else ""
            return TransferCardLine(what + queue, failed = false)
        }
        if (waiting > 0) return TransferCardLine("传输排队中 $waiting 个", failed = false)
        if (failed > 0) {
            return TransferCardLine("$failed 个传输失败 · 点此查看", failed = true)
        }
        return null
    }

    /// Rows that still hold the queue: the running one and everything waiting
    /// behind it. Finished rows (done/failed/cancelled) are not counted, so the
    /// 全部取消 button disappears exactly when there is nothing left to stop.
    fun activeCount(tasks: List<TransferTask>): Int = tasks.count { it.active }

    /// What 全部取消 will actually do, in the queue's own numbers. A batch that
    /// has not started has nothing to lose; a running download leaves a partial
    /// file behind and that is the part worth warning about.
    fun cancelSummary(tasks: List<TransferTask>): String {
        val running = tasks.count { it.status == TransferStatus.RUNNING }
        val waiting = tasks.count { it.status == TransferStatus.QUEUED }
        return when {
            running > 0 && waiting > 0 ->
                "将停止正在进行的传输，并取消排队的 $waiting 个；未下载完的部分会被删除。"
            running > 0 -> "将停止正在进行的传输，未下载完的部分会被删除。"
            waiting > 1 -> "将取消排队的 $waiting 个传输，还没有开始传任何数据。"
            else -> "将取消排队中的传输，还没有开始传任何数据。"
        }
    }
}
