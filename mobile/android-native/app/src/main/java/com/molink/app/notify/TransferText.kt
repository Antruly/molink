package com.molink.app.notify

/// One transfer that has just ended, reduced to the words a shade row needs.
/// Kept free of Android and protocol types so the copy can be unit tested: a
/// transfer that finishes while the user is on another app is the only report
/// they get, and it has to name the file and say whether it worked.
data class FinishedTransfer(
    val name: String,
    val upload: Boolean,
    val failed: Boolean,
    /// The row's own line ("已保存到 Download/moLink/x.bin", "主机长时间没有
    /// 确认上传，请重试"). Already written for a person, so it is reused as is.
    val detail: String,
)

data class TransferNoticeText(val title: String, val text: String)

/// Title and body for a session's batch of finished transfers, or null when
/// there is nothing to say. One row per session instead of one per file: a
/// ten-file batch is one event to the user, and the shade should not fill with
/// ten rows that all say the same thing.
fun transferNoticeText(items: List<FinishedTransfer>): TransferNoticeText? {
    if (items.isEmpty()) return null
    val failures = items.count { it.failed }
    val last = items.last()
    if (items.size == 1) {
        val verb = if (last.upload) "上传" else "下载"
        val result = if (last.failed) "失败" else "完成"
        return TransferNoticeText(
            title = "$verb$result · ${last.name}",
            text = last.detail.ifBlank {
                if (last.failed) "传输没有完成，打开文件页可以重试。" else "已完成"
            },
        )
    }
    val title = if (failures > 0) {
        "${items.size} 个传输结束 · $failures 个失败"
    } else {
        "${items.size} 个传输已完成"
    }
    return TransferNoticeText(
        title = title,
        text = last.detail.ifBlank { "最后一个：${last.name}" },
    )
}

/// One row per session, so a batch updates the row it already owns instead of
/// adding another -- the same id carries the running progress and then the
/// result, so a finished batch replaces its own progress bar. Kept away from
/// `noticeId`/`stopId` ranges because those notifications belong to the same
/// app and must not cancel each other.
fun transferNoticeId(address: String): Int = 0x7D0000 or (address.hashCode() and 0xFFFF)

/// A cancel request from the progress row. Its own range: a PendingIntent's
/// request code must not collide with the open one, or a tap on the row would
/// arrive as a cancel.
fun transferCancelId(address: String): Int = 0x7D8000 or (address.hashCode() and 0x7FFF)
