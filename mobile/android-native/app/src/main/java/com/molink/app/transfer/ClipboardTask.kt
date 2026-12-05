package com.molink.app.transfer

import com.molink.app.net.HostClipboardFile

/// The transfer row a clipboard file should show.
///
/// Clipboard ids restart at 1 for every new selection, so `sourceId` alone
/// would let yesterday's transfer of another file claim today's row (the panel
/// then says 已保存 for a file that was never taken). The name and the size are
/// part of the match for every status: an old failed pull of the same name but
/// another size must not become this file's 重试, or it would pull the wrong
/// bytes. A second copy of the same name lands as `a (1).bin` and is matched
/// by its base name.
internal fun clipboardTaskFor(
    file: HostClipboardFile,
    tasks: List<TransferTask>,
): TransferTask? = tasks.lastOrNull { task ->
    task.sourceId == file.id &&
        baseName(task.name) == baseName(file.name) &&
        task.size == file.size
}

/// `a (3).bin` → `a.bin`: the name a saved duplicate of `a.bin` takes.
internal fun baseName(name: String): String {
    val dot = name.lastIndexOf('.')
    val stem = if (dot > 0) name.substring(0, dot) else name
    val ext = if (dot > 0) name.substring(dot) else ""
    return stem.replace(Regex(" \\(\\d+\\)$"), "") + ext
}
