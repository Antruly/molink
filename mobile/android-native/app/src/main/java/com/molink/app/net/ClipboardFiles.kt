package com.molink.app.net

/// One file on the host's clipboard, as announced by `clipboard` /
/// `clipboard-sync` (`files` array in protocol 4.9). `id` is the session-wide,
/// 1-based number that a `file`/`clipboard-pull` request carries; `path` is a
/// host-side detail the phone must not use for downloading (the host
/// re-enumerates the clipboard on every pull, so only `id` is meaningful).
data class HostClipboardFile(
    val id: Int,
    val name: String,
    val size: Long,
) {
    /// A zero-byte file is legal (an empty document copied on the host); a
    /// missing id or a negative size could never complete a pull.
    val pullable: Boolean get() = id > 0 && size >= 0
}

/// Whether @p text is the `text/uri-list` form a host with a file clipboard
/// also announces. The host describes the same copy twice — as the raw URI
/// list (`file:///path` per line, sometimes preceded by `copy`/`cut`) and as
/// the `files` array — so the text half must not be shown as the clipboard
/// text nor clear the file list.
internal fun isFileUriList(text: String): Boolean {
    var sawUri = false
    for (raw in text.lineSequence()) {
        val line = raw.trim()
        if (line.isEmpty() || line.startsWith("#")) continue
        if (line.startsWith("file://", ignoreCase = true)) {
            sawUri = true
            continue
        }
        if (!sawUri && (line.equals("copy", true) || line.equals("cut", true))) continue
        return false
    }
    return sawUri
}

/// One host clipboard file being pulled range by range.
///
/// The host answers every `clipboard-pull` with a `0x18` packet that carries
/// the file id, a status, the offset and the bytes (at most 256 KiB). The
/// state here is deliberately pure: the socket code feeds replies in and asks
/// what to request next, so the wire rules can be unit tested without a
/// server. A refusal must never leave a half file behind, so every reply that
/// does not advance the offset exactly becomes `Refused`.
class ClipboardPull(val id: Int, val size: Long) {
    /// Bytes accepted so far; always the offset of the next request.
    var received = 0L
        private set

    val done: Boolean get() = received >= size

    /// The next range to ask for, or null once the file is complete.
    fun next(): Range? {
        if (done) return null
        val left = size - received
        val length = minOf(CHUNK_BYTES.toLong(), left).toInt()
        return Range(id, received, length)
    }

    /// Judges one host reply against the request that produced it. @p bytes is
    /// the payload length, not the payload itself: the caller writes the data
    /// only after `Accepted`.
    fun accept(id: Int, status: Int, offset: Long, bytes: Int): Reply {
        if (id != this.id) {
            return Reply.Refused("主机返回了另一个剪贴板文件（$id），请重新打开剪贴板后再试。")
        }
        when (status) {
            STATUS_CLIPBOARD_CHANGED ->
                return Reply.Refused("主机剪贴板已经变化，这个文件不在剪贴板里了。")
            STATUS_READ_FAILED ->
                return Reply.Refused("主机读不出这个剪贴板文件，请重新复制后再试。")
            STATUS_OK -> Unit
            else -> return Reply.Refused("主机返回了未知状态（$status）。")
        }
        if (offset != received) {
            return Reply.Refused("主机返回的偏移不对（第 $offset 字节，应为第 $received 字节）。")
        }
        if (bytes <= 0) {
            // An empty chunk at a non-final offset would spin forever; the
            // final byte arrives in the chunk before the offset reaches size.
            return Reply.Refused("主机没有返回文件内容。")
        }
        if (bytes > size - received) {
            return Reply.Refused("主机返回的内容超过文件大小。")
        }
        received += bytes
        return Reply.Accepted(complete = received >= size)
    }

    sealed interface Reply {
        /// @p complete means the file is whole; the caller still writes the
        /// bytes of this last chunk before publishing the file.
        data class Accepted(val complete: Boolean) : Reply

        /// The pull cannot continue; the partial file must be discarded.
        data class Refused(val message: String) : Reply
    }

    data class Range(val id: Int, val offset: Long, val length: Int)

    companion object {
        /// The host caps a clipboard-pull reply at 256 KiB.
        const val CHUNK_BYTES = 256 * 1024

        /// The host truncates its file list at eight entries, so the panel
        /// never has to page.
        const val MAX_FILES = 8

        const val STATUS_OK = 0
        const val STATUS_READ_FAILED = 1
        const val STATUS_CLIPBOARD_CHANGED = 2
    }
}
