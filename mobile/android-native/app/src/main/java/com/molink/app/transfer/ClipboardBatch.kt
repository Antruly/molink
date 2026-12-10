package com.molink.app.transfer

/// Bookkeeping for one "send phone files to the host clipboard" pick.
///
/// The upload itself runs on the ordinary transfer queue, so progress,
/// cancellation and 仅 Wi-Fi 传文件 behave exactly like any other upload. What
/// the clipboard needs on top of that is the *set* of host paths the uploads
/// hand back, sent in one `clipboard-set` once the last file has settled: a
/// half-applied clipboard (two of three files) would paste an incomplete set
/// and look like a successful copy.
///
/// The class is pure so the counting rules can be tested without a host: an
/// upload that settles without a path (failed, cancelled, refused) still
/// releases its id, and a pick where every file failed reports `EMPTY`
/// instead of sending an empty `clipboard-set`.
class ClipboardBatch(ids: Collection<Long>) {
    enum class Outcome {
        /// The id does not belong to this pick (an ordinary transfer, or a
        /// late event after the batch already settled).
        IGNORED,

        /// Some file of this pick is still uploading.
        WAITING,

        /// Every file settled and at least one host path is known.
        READY,

        /// Every file settled but none produced a host path.
        EMPTY,
    }

    private val pending: MutableSet<Long> = ids.toMutableSet()
    private val members: Set<Long> = ids.toSet()
    private val collected = mutableListOf<String>()

    val total: Int = ids.size

    /// True for every id of this pick, settled or not. The upload rows use it
    /// to keep their ordinary "已保存到主机" notice quiet: the clipboard
    /// sentence is the one that matters there.
    fun owns(id: Long): Boolean = id in members

    /// Number of files that settled so far, whether or not they produced a
    /// path. Drives the panel's "已上传 N / M" line.
    val settled: Int get() = total - pending.size

    /// Host paths from the uploads that finished. Only meaningful after
    /// `Outcome.READY`.
    val paths: List<String> get() = collected.toList()

    /// Records the end of one upload. @p hostPath is the absolute path the
    /// host reported in `done`, or null when the transfer failed, was
    /// cancelled, or ended without a path.
    fun settle(id: Long, hostPath: String?): Outcome {
        if (!pending.remove(id)) return Outcome.IGNORED
        if (!hostPath.isNullOrBlank()) collected += hostPath
        return when {
            pending.isNotEmpty() -> Outcome.WAITING
            collected.isEmpty() -> Outcome.EMPTY
            else -> Outcome.READY
        }
    }

    companion object {
        /// The host answers `clipboard-set` with an English reason. Only the
        /// "there is no file clipboard here" one tells the user something they
        /// can act on (the files did upload; only the paste is impossible), so
        /// it gets its own sentence instead of leaking protocol text.
        fun failureText(raw: String): String {
            val why = raw.trim()
            return when {
                why.contains("does not support file lists", ignoreCase = true) ||
                    why.contains("does not support images", ignoreCase = true) ->
                    "主机没有可用的文件剪贴板（例如没有图形会话），文件已保存在主机上，但无法粘贴。"
                why.contains("no valid files", ignoreCase = true) ->
                    "主机没有找到刚上传的文件，没能放进剪贴板。"
                why.isEmpty() -> "主机没能把文件放进剪贴板。"
                else -> "主机没能把文件放进剪贴板，请稍后在主机上重试。"
            }
        }
    }
}

/// What the clipboard panel shows while a pick is on its way to the host.
data class ClipboardSendState(
    val running: Boolean = false,
    val total: Int = 0,
    val settled: Int = 0,
    /// Final sentence for the user; empty while nothing has been sent yet.
    val message: String = "",
    /// True when the last attempt ended badly, so the sentence is drawn in the
    /// danger colour instead of muted grey.
    val failed: Boolean = false,
)
