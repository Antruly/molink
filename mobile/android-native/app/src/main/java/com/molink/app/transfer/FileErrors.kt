package com.molink.app.transfer

import org.json.JSONObject

/// The host answers a refused file action with `ok:false` and, on newer cores,
/// a machine-readable `code` (`channel_off` for a session that never
/// negotiated the file channel, `forbidden_path` for the write sandbox, ...).
///
/// The panel must show that code, not a generic sentence: `channel_off` is
/// fixed by declaring the channel, while `forbidden_path` is a host setting a
/// retry cannot change. A refusal from an older host has no `code`; its
/// message is then the only thing there is to show.
object FileErrors {

    /// Codes the host sends for file traffic specifically. `MolinkConnection`
    /// uses this to keep such a refusal inside the file panel instead of
    /// treating it as a dead socket and reconnecting (which would just repeat
    /// the same refusal).
    private val FILE_CODES = setOf(
        "channel_off",
        "forbidden_path",
        "file_failed",
        "file_channel",
        "bad_path",
        "file_too_large",
        "too_many_downloads",
        "unknown_transfer",
    )

    fun isFileCode(code: String): Boolean = code.trim() in FILE_CODES

    /// The sentence under the file list / on the failed row. The raw code is
    /// always part of it when the host sent one.
    fun describe(code: String, message: String): String {
        val rawCode = code.trim()
        val detail = message.trim()
        if (rawCode.isEmpty()) {
            return detail.ifEmpty { "主机拒绝了请求" }
        }
        val hint = hint(rawCode)
        return when {
            detail.isNotEmpty() -> "主机返回错误码 $rawCode：$detail"
            hint.isNotEmpty() -> "主机返回错误码 $rawCode（$hint）"
            else -> "主机返回错误码 $rawCode"
        }
    }

    /// `null` when the message carries no code: an old host answers with a
    /// plain `message`, and inventing a code would hide the real reason.
    fun from(message: JSONObject): Pair<String, String>? {
        val code = message.optString("code").trim()
        if (code.isEmpty()) return null
        return code to message.optString("message")
    }

    private fun hint(code: String): String = when (code) {
        "channel_off" -> "这个会话没有开通文件通道"
        "forbidden_path" -> "主机不允许访问这个位置"
        "bad_path" -> "路径不合法"
        "file_too_large" -> "文件超过主机允许的大小"
        "too_many_downloads" -> "主机同时下载的文件太多"
        "unknown_transfer" -> "主机已经不记得这个传输"
        else -> ""
    }
}
