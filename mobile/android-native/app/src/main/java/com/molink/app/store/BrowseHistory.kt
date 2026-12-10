package com.molink.app.store

import android.content.Context

/// Where the file panel lands when it opens for a host.
///
/// Without this the panel always started at the volume list, so a user who
/// downloads from the same folder every day climbed back down it every time.
/// The folder is remembered per host address (two hosts on one LAN have
/// different folder layouts) and survives a process kill, like 最近连接.
object BrowseMemory {
    /// Path to request on open. A host that has never been browsed, or whose
    /// last visit was the volume list, asks for the roots with an empty path.
    fun startPath(remembered: String?): String = remembered?.trim().orEmpty()

    /// True when a failed `browse` was the remembered folder, which means the
    /// host no longer has it and the panel should fall back to the volume list
    /// instead of showing an error page. A failure on any other folder is a
    /// normal "cannot open this folder" and keeps the current page.
    fun staleRestore(attempted: String, remembered: String?): Boolean =
        attempted.isNotEmpty() && attempted == remembered?.trim().orEmpty()
}

/// Persists [BrowseMemory]'s path per host in its own preference file. Kept
/// out of `app_settings` so browsing does not rewrite the settings page's
/// switches, and keyed by the full address the session was dialled with.
class BrowseHistory(context: Context) {
    private val prefs = context.applicationContext
        .getSharedPreferences(PREFS, Context.MODE_PRIVATE)

    fun remembered(address: String): String? = prefs.getString(key(address), null)

    fun remember(address: String, path: String) {
        prefs.edit().putString(key(address), path).apply()
    }

    fun forget(address: String) {
        prefs.edit().remove(key(address)).apply()
    }

    private fun key(address: String): String = "host:$address"

    private companion object {
        const val PREFS = "browse_history"
    }
}
