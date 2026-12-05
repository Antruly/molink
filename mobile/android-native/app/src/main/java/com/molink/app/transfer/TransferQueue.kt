package com.molink.app.transfer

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
