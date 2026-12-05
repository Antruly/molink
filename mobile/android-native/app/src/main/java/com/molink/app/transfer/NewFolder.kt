package com.molink.app.transfer

import java.util.Locale

/// The name typed into 新建文件夹, checked before it goes to the host.
///
/// The host cleans a segment before creating it (`clean_file_name` drops
/// separators and trims dots/spaces, Windows refuses device names), so a name
/// that it would quietly rewrite is refused here with a reason instead of
/// turning into a different folder than the one typed. Keeping this a pure
/// function makes the rules testable without a host.
object NewFolder {

    /// Long enough for a date-stamped project folder, short enough that the
    /// row in the file list still shows something after the icon.
    const val MAX_CHARS = 60

    /// Windows refuses these names in any case and with any extension; a host
    /// on Linux would accept them, but a folder that cannot later be renamed
    /// or copied on Windows is not worth creating.
    private val RESERVED = setOf("CON", "PRN", "AUX", "NUL") +
        (1..9).flatMap { listOf("COM$it", "LPT$it") }

    /// Null when `raw` can be sent as-is, otherwise the sentence shown under
    /// the field. Trimmed first: a name with padding is what a clipboard paste
    /// usually produces.
    fun invalidReason(raw: String): String? {
        val name = raw.trim()
        if (name.isEmpty()) return "请输入文件夹名称"
        if (name.length > MAX_CHARS) return "名称最长 $MAX_CHARS 个字"
        if (name.any { it == '/' || it == '\\' }) return "名称里不能带斜杠"
        if (name.any { it in ":\"*?<>|" }) return "名称里不能带 : * ? \" < > |"
        if (name.any { it.code < 0x20 || it.code == 0x7f }) return "名称里不能带控制字符"
        if (name.startsWith('.') || name.endsWith('.')) return "名称不能以点开头或结尾"
        val base = name.substringBefore('.').trim().uppercase(Locale.ROOT)
        if (base in RESERVED) return "「$base」是系统保留名称，换一个"
        return null
    }

    /// What the field should hand to the host: the trimmed text. Only call it
    /// once `invalidReason` returned null.
    fun name(raw: String): String = raw.trim()

    /// The host's refusal text is an English errno sentence
    /// ("could not create the folder: Permission denied"); the panel speaks
    /// Chinese, so the two common filesystem refusals are translated and
    /// anything else is kept verbatim rather than guessed at.
    fun failureText(message: String): String {
        val text = message.trim()
        return when {
            text.contains("Permission denied", ignoreCase = true) ->
                "主机没有写入该位置的权限。"
            text.contains("Read-only file system", ignoreCase = true) ->
                "主机的这个位置是只读的。"
            text.contains("No space left on device", ignoreCase = true) ->
                "主机磁盘空间不足。"
            text.isEmpty() -> "主机拒绝了请求。"
            else -> text
        }
    }
}
