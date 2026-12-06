package com.molink.app.transfer

/// The shade row that stays up while a transfer is moving. The task queue
/// lives in the file browser, so a download that keeps running after the user
/// goes home, switches app or locks the phone would otherwise be invisible
/// until it ends; the home card covers the home page only, and the lock screen
/// shows nothing at all.
data class TransferProgressLine(
    val title: String,
    /// Second line: percent, bytes, and (once a second reading exists) speed
    /// and time left -- the same numbers the queue row shows.
    val text: String,
    /// 0..100 for the progress bar.
    val percent: Int,
    /// True when nothing has started yet (only queued rows), so the bar is a
    /// spinner instead of a frozen 0%.
    val indeterminate: Boolean,
)

object TransferProgress {

    /// The row for the queue as it stands, or null when there is nothing
    /// moving. Finished, failed and cancelled rows never keep it alive: the
    /// result row replaces it once the batch ends.
    fun line(tasks: List<TransferTask>): TransferProgressLine? {
        val running = tasks.filter { it.status == TransferStatus.RUNNING }
        val waiting = tasks.count { it.status == TransferStatus.QUEUED }
        if (running.isEmpty()) {
            if (waiting == 0) return null
            // A batch that is still waiting for the first byte: say so instead
            // of showing a 0% bar that looks stuck.
            return TransferProgressLine(
                title = "传输排队中 $waiting 个",
                text = "还没有开始传数据。",
                percent = 0,
                indeterminate = true,
            )
        }
        if (running.size == 1) {
            val task = running.first()
            val verb = if (task.kind == TransferKind.DOWNLOAD) "正在下载" else "正在上传"
            val percent = task.percent.coerceIn(0, 100)
            val text = buildString {
                append("$percent% · ${bytes(task.done)}/${bytes(task.size)}")
                val speed = TransferRate.speedLabel(task.rateBps)
                if (speed.isNotEmpty()) {
                    append(" · $speed")
                    val eta = TransferRate.etaLabel(
                        TransferRate.etaSeconds(task.size, task.done, task.rateBps),
                    )
                    if (eta.isNotEmpty()) append(" · $eta")
                }
                if (waiting > 0) append(" · 又排了 $waiting 个")
            }
            // The percentage also rides in the title: the shade's progress
            // template draws only the title and the bar when collapsed, so a
            // percent that lived in the text line would be invisible until the
            // row is expanded (measured on Android 14).
            return TransferProgressLine("$verb $percent% · ${task.name}", text, percent, false)
        }
        // Several rows at once only happens when one finished and the next
        // started before the collector ran; sum them so the bar still moves.
        val total = running.sumOf { it.size }
        val done = running.sumOf { it.done.coerceIn(0L, it.size.coerceAtLeast(0L)) }
        val percent = if (total > 0L) ((done * 100) / total).toInt().coerceIn(0, 100) else 0
        val text = buildString {
            append("整体 $percent%")
            if (waiting > 0) append(" · 又排了 $waiting 个")
        }
        return TransferProgressLine("正在传输 ${running.size} 个文件 · $percent%", text, percent, false)
    }

    private fun bytes(value: Long): String = when {
        value >= 1L shl 30 -> "%.1f GB".format(value.toDouble() / (1L shl 30))
        value >= 1L shl 20 -> "%.1f MB".format(value.toDouble() / (1L shl 20))
        value >= 1L shl 10 -> "%.0f KB".format(value.toDouble() / (1L shl 10))
        else -> "$value B"
    }
}
