package com.molink.app.transfer

/// Selecting several files in one folder and taking them in one action.
///
/// The browser used to offer only one row at a time, which makes moving a
/// folder's worth of small files a tap-per-file chore. Selection is local to
/// the folder on screen: leaving the folder drops it, because the same name in
/// another folder is another file.
object BrowseSelection {

    /// Flips one file in or out of the selection. Folders are never selected:
    /// downloading a folder would mean the host packing it, which the protocol
    /// does not do.
    fun toggle(selected: Set<String>, entry: RemoteEntry): Set<String> =
        if (entry.dir) selected
        else if (entry.name in selected) selected - entry.name
        else selected + entry.name

    /// Adds every file among `entries` to the selection (folders skipped).
    /// `entries` is what the filter left on screen, so "全选" means "all
    /// visible files", not a silent sweep of the folder behind the query.
    fun selectAll(selected: Set<String>, entries: List<RemoteEntry>): Set<String> =
        selected + entries.filter { !it.dir }.map { it.name }

    /// The rows a download would actually queue: files still present in the
    /// folder that are selected, in the folder's own order (not tap order), so
    /// the queue reads top-to-bottom like the list it came from.
    fun chosen(entries: List<RemoteEntry>, selected: Set<String>): List<RemoteEntry> =
        entries.filter { !it.dir && it.name in selected }
}

/// Wording for a multi-file download.
object DownloadBatch {

    /// What to say after queueing @p queued files. A single file needs no
    /// sentence: its row in the queue already says the name and progress.
    fun notice(queued: Int): String? = when {
        queued <= 0 -> null
        queued == 1 -> null
        else -> "已加入 $queued 个下载任务，按顺序下载。"
    }
}
