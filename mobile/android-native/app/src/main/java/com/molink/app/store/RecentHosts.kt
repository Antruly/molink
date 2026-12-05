package com.molink.app.store

import android.content.Context
import org.json.JSONArray
import org.json.JSONObject

/// A host the user connected to before, as the home screen remembers it.
/// `favorite` pins it above the rest of the list: the few machines someone
/// actually works on should not slide down every time another one is opened.
data class RecentHost(
    val address: String,
    val label: String,
    val lastUsed: Long,
    val favorite: Boolean = false,
)

/// The order the home page shows: pinned hosts on top, then the normal recent
/// block. Ties keep the newest first and the address last so the list never
/// wobbles between reads. Pure, so the ordering is unit-tested without the
/// preferences (and without `org.json`, which the JVM stub cannot run).
internal fun orderRecentHosts(hosts: List<RecentHost>): List<RecentHost> =
    hosts
        .distinctBy { it.address }
        .sortedWith(
            compareByDescending<RecentHost> { it.favorite }
                .thenByDescending { it.lastUsed }
                .thenBy { it.address },
        )

/// What the clear-all dialog promises, so the count and the fate of the pins
/// are stated before anything is removed. Removing a recent host only forgets
/// the shortcut: the machine, its sessions and its settings on the phone are
/// untouched, and typing the address connects again.
internal fun clearRecentsNotice(count: Int, favorites: Int): String {
    if (count <= 0) return "最近连接已经是空的。"
    val hosts = "$count 个最近连接会从列表移除"
    val pinned = if (favorites > 0) "（其中 $favorites 个已收藏）" else ""
    return "$hosts$pinned，之后需要重新输入地址才能连接。"
}

/// The home screen's recent hosts, kept in the app's own preferences so the
/// list survives a restart or an update. Only the address, a display label and
/// the time are stored: the verification code is a per-connection credential,
/// not part of who the device is, and writing it to disk would leave it
/// readable by anyone with access to the phone's data.
class RecentHostStore(context: Context) {
    private val prefs = context.getSharedPreferences(PREFS, Context.MODE_PRIVATE)

    /// Favourites first, then most recent. Malformed entries are skipped
    /// instead of failing the whole list: one bad write must not hide every
    /// other host.
    fun list(): List<RecentHost> {
        val raw = prefs.getString(KEY_HOSTS, null) ?: return emptyList()
        val array = runCatching { JSONArray(raw) }.getOrNull() ?: return emptyList()
        val hosts = ArrayList<RecentHost>(array.length())
        for (i in 0 until array.length()) {
            val item = array.optJSONObject(i) ?: continue
            val address = item.optString("address").trim()
            if (address.isEmpty()) continue
            hosts.add(
                RecentHost(
                    address = address,
                    label = item.optString("label").ifBlank { address },
                    lastUsed = item.optLong("last_used"),
                    favorite = item.optBoolean("favorite", false),
                ),
            )
        }
        return ordered(hosts)
    }

    /// Moves `address` to the front of the recent block (or adds it) and
    /// returns the new list, so the caller can update its state without
    /// re-reading the preferences. A pinned host stays pinned: connecting to
    /// it again is not a reason to lose the star.
    fun remember(address: String, label: String): List<RecentHost> {
        val previous = list().firstOrNull { it.address == address }
        val next = ArrayList<RecentHost>()
        next.add(
            RecentHost(
                address = address,
                label = label.ifBlank { address },
                lastUsed = System.currentTimeMillis(),
                favorite = previous?.favorite == true,
            ),
        )
        for (host in list()) if (host.address != address) next.add(host)
        return save(next)
    }

    /// Pins or unpins a host. Written immediately, so the choice survives a
    /// restart even if the app is killed while the session is still open.
    fun setFavorite(address: String, favorite: Boolean): List<RecentHost> {
        val wanted = address.trim()
        if (wanted.isEmpty()) return list()
        return save(
            list().map { if (it.address == wanted) it.copy(favorite = favorite) else it },
        )
    }

    fun forget(address: String): List<RecentHost> =
        save(list().filter { it.address != address })

    /// Drops the whole list. Favourites go too: they are part of the list, and
    /// leaving them behind would make "清空" look broken with a pinned host
    /// still on the page. The dialog states that before it runs.
    fun clearAll(): List<RecentHost> = save(emptyList())

    /// Gives a saved host a new display name. The address is the identity, so
    /// the entry keeps its position and its last-used time; only the label
    /// changes. A blank name falls back to the address, which is what the card
    /// shows for a host nobody has renamed.
    fun rename(address: String, label: String): List<RecentHost> {
        val wanted = address.trim()
        if (wanted.isEmpty()) return list()
        val name = label.trim().ifBlank { wanted }
        return save(
            list().map { if (it.address == wanted) it.copy(label = name) else it },
        )
    }

    private fun ordered(hosts: List<RecentHost>): List<RecentHost> = orderRecentHosts(hosts)

    private fun save(hosts: List<RecentHost>): List<RecentHost> {
        // Trim on the ordered list so a pin is never the entry that falls off
        // the end when the list is full.
        val kept = ordered(hosts).take(MAX_ENTRIES)
        val array = JSONArray()
        for (host in kept) {
            array.put(
                JSONObject()
                    .put("address", host.address)
                    .put("label", host.label)
                    .put("last_used", host.lastUsed)
                    .put("favorite", host.favorite),
            )
        }
        prefs.edit().putString(KEY_HOSTS, array.toString()).apply()
        return kept
    }

    private companion object {
        const val PREFS = "recents"
        const val KEY_HOSTS = "hosts"
        /// Enough to cover a few machines without turning the home screen into
        /// an endless list on a phone.
        const val MAX_ENTRIES = 8
    }
}
