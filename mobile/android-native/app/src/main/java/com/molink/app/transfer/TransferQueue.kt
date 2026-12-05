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
}
