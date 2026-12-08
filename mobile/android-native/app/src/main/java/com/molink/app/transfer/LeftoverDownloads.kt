package com.molink.app.transfer

import android.content.ContentResolver
import android.content.ContentUris
import android.os.Build
import android.os.Bundle
import android.provider.MediaStore
import android.util.Log
import java.io.File

/// Downloads that never finished because their writer died.
///
/// A download is inserted into MediaStore as a pending row (`IS_PENDING=1`)
/// and published only after the last byte lands; a cancelled or failed
/// transfer deletes it. If the process is killed in between -- the user swipes
/// the task away, an update replaces the APK, the system reclaims the app -- the
/// row and its `.pending-…` file stay behind: no file manager lists them, no
/// queue row owns them, and nothing will ever finish them. The next cold start
/// removes them.
///
/// The decision of what counts as ours is a pure function so it can be tested
/// without MediaStore: a row inside `Download/moLink` that is still pending.
object LeftoverDownloads {

    private const val TAG = "MolinkFiles"

    /// The folder every download is written into. MediaStore stores the value
    /// with a trailing slash and may or may not carry the one it was given.
    const val FOLDER = "Download/moLink"

    /// True for the relative path of our own download folder. A pending row
    /// elsewhere belongs to something else (another feature, another app's row
    /// that leaked into our query) and must not be deleted.
    fun isOurFolder(relativePath: String?): Boolean {
        val cleaned = relativePath?.trim()?.trimEnd('/') ?: return false
        return cleaned.equals(FOLDER, ignoreCase = true)
    }

    /// One line for the log. Cleanup is a repair, not news: the user never saw
    /// the half file, so there is no notice to show. The names are capped so a
    /// batch of twenty downloads does not fill a whole log line.
    fun report(names: List<String>): String {
        if (names.isEmpty()) return "没有未完成的下载"
        val shown = names.take(3).joinToString("、")
        val rest = names.size - 3
        return if (rest > 0) {
            "已清理 ${names.size} 个未完成的下载（$shown 等 $rest 个）"
        } else {
            "已清理 ${names.size} 个未完成的下载（$shown）"
        }
    }

    /// Files the current downloader writes and never wants back. A download
    /// streams into `<name>.part` and is renamed only after the last byte, so
    /// a `.part` can only be the remains of a process that died mid-transfer.
    /// (MediaStore rows from older builds are still handled by [cleanNow].)
    fun isPartFile(name: String): Boolean =
        name.endsWith(".part") && name.length > ".part".length

    /// Removes every `*.part` in the app's own `Download/moLink` folder and
    /// returns the names it removed. Run at cold start only: nothing can be
    /// transferring before a session exists.
    fun sweepAppFolder(dir: File): List<String> {
        val removed = mutableListOf<String>()
        val parts = dir.listFiles { file -> file.isFile && isPartFile(file.name) }
            ?: return removed
        for (file in parts) {
            if (runCatching { file.delete() }.getOrDefault(false)) {
                removed += file.name.removeSuffix(".part")
            }
        }
        return removed
    }

    /// Removes every pending download this app left behind and returns the
    /// names it removed. Deleting the row also deletes the file MediaStore
    /// wrote under `.pending-<id>-<name>`, which is why a plain directory sweep
    /// is not needed.
    ///
    /// Pending rows of other apps are invisible to this query, so a row that
    /// comes back is ours; the folder check stays as the second gate, because a
    /// pending row created by an earlier version may live somewhere else.
    fun cleanNow(resolver: ContentResolver): List<String> {
        if (Build.VERSION.SDK_INT < Build.VERSION_CODES.Q) return emptyList()
        val removed = mutableListOf<String>()
        var scanned = 0
        try {
            // MediaStore hides pending rows from a plain query even for the app
            // that inserted them; `QUERY_ARG_MATCH_PENDING = MATCH_INCLUDE` is
            // what makes them come back (API 30+, added with the query-args
            // overload). On API 29 the owner sees its own pending rows anyway.
            val projection = arrayOf(
                MediaStore.MediaColumns._ID,
                MediaStore.MediaColumns.DISPLAY_NAME,
                MediaStore.MediaColumns.RELATIVE_PATH,
                MediaStore.MediaColumns.IS_PENDING,
            )
            val args = Bundle().apply {
                putString(
                    ContentResolver.QUERY_ARG_SQL_SELECTION,
                    "${MediaStore.MediaColumns.RELATIVE_PATH} LIKE ?",
                )
                putStringArray(
                    ContentResolver.QUERY_ARG_SQL_SELECTION_ARGS,
                    arrayOf("$FOLDER%"),
                )
                if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.R) {
                    putInt(MediaStore.QUERY_ARG_MATCH_PENDING, MediaStore.MATCH_INCLUDE)
                }
            }
            resolver.query(
                MediaStore.Downloads.EXTERNAL_CONTENT_URI,
                projection,
                args,
                null,
            )?.use { cursor ->
                scanned = cursor.count
                val idColumn = cursor.getColumnIndexOrThrow(MediaStore.MediaColumns._ID)
                val nameColumn = cursor.getColumnIndexOrThrow(MediaStore.MediaColumns.DISPLAY_NAME)
                val pathColumn = cursor.getColumnIndexOrThrow(MediaStore.MediaColumns.RELATIVE_PATH)
                val pendingColumn = cursor.getColumnIndexOrThrow(MediaStore.MediaColumns.IS_PENDING)
                while (cursor.moveToNext()) {
                    if (cursor.getInt(pendingColumn) != 1) continue
                    val id = cursor.getLong(idColumn)
                    val name = cursor.getString(nameColumn) ?: "file"
                    if (!isOurFolder(cursor.getString(pathColumn))) continue
                    val uri = ContentUris.withAppendedId(
                        MediaStore.Downloads.EXTERNAL_CONTENT_URI, id,
                    )
                    // The query snapshot is taken before this process can start
                    // a transfer of its own (a download needs a connected
                    // session and a browsed folder), so every row here belongs
                    // to an earlier process. A row that still cannot be
                    // deleted stays until a later cold start.
                    val deleted = runCatching { resolver.delete(uri, null, null) }
                        .getOrDefault(0)
                    if (deleted > 0) removed += name
                }
            }
            Log.i(TAG, "pending scan rows=$scanned cleaned=${removed.size}")
        } catch (e: Exception) {
            // A storage provider that refuses the query must not take the app
            // down at start; the leftovers simply stay until a later run.
            Log.w(TAG, "pending download cleanup failed: ${e.message}")
        }
        return removed
    }
}
