package com.molink.app.transfer

/// How the file panel orders one folder.
///
/// Folders stay above files in both directions: reversing the order should
/// turn names around, not bury every folder under the files. The choice is a
/// phone-side preference, so it survives leaving the panel and keeps a folder
/// the way the user last read it.
enum class BrowseSort(val wire: String, val label: String) {
    NAME_ASC("name_asc", "名称 ↑"),
    NAME_DESC("name_desc", "名称 ↓"),
    ;

    fun toggled(): BrowseSort = if (this == NAME_ASC) NAME_DESC else NAME_ASC

    companion object {
        fun fromWire(raw: String?): BrowseSort =
            entries.firstOrNull { it.wire == raw } ?: NAME_ASC
    }
}

/// The folder as the phone shows it: one host listing, filtered by a typed
/// query and ordered by name. Both steps run locally, so typing costs no
/// round-trip and a folder with thousands of entries is searched as fast as
/// the text arrives; the host keeps sending the folder in its own order.
object BrowseList {

    /// Entries matching `query` (case-insensitive substring of the name; an
    /// empty query keeps everything), folders first, then by name.
    fun arrange(
        entries: List<RemoteEntry>,
        query: String,
        sort: BrowseSort,
    ): List<RemoteEntry> {
        val needle = query.trim()
        val matching =
            if (needle.isEmpty()) entries
            else entries.filter { it.name.contains(needle, ignoreCase = true) }
        return matching.sortedWith(
            // `!dir` is false for folders, so folders sort first.
            compareBy<RemoteEntry> { !it.dir }
                .thenComparator { a, b -> compareNames(a.name, b.name, sort) },
        )
    }

    /// A name comparison that ignores case (a phone folder should not put
    /// `Zeta` above `apple`), falls back to the raw name so entries that
    /// differ only in case keep a stable order, and flips with the sort.
    private fun compareNames(a: String, b: String, sort: BrowseSort): Int {
        val folded = a.compareTo(b, ignoreCase = true)
        val base = if (folded != 0) folded else a.compareTo(b)
        return if (sort == BrowseSort.NAME_DESC) -base else base
    }
}
