package com.molink.app.store

import android.content.Context
import org.json.JSONArray
import org.json.JSONObject

/// A host the user connected to before, as the home screen remembers it.
data class RecentHost(val address: String, val label: String, val lastUsed: Long)

/// The home screen's recent hosts, kept in the app's own preferences so the
/// list survives a restart or an update. Only the address, a display label and
/// the time are stored: the verification code is a per-connection credential,
/// not part of who the device is, and writing it to disk would leave it
/// readable by anyone with access to the phone's data.
class RecentHostStore(context: Context) {
    private val prefs = context.getSharedPreferences(PREFS, Context.MODE_PRIVATE)

    /// Most recent first. Malformed entries are skipped instead of failing the
    /// whole list: one bad write must not hide every other host.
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
                ),
            )
        }
        return hosts.sortedByDescending { it.lastUsed }
    }

    /// Moves `address` to the front (or adds it) and returns the new list, so
    /// the caller can update its state without re-reading the preferences.
    fun remember(address: String, label: String): List<RecentHost> {
        val next = ArrayList<RecentHost>()
        next.add(
            RecentHost(
                address = address,
                label = label.ifBlank { address },
                lastUsed = System.currentTimeMillis(),
            ),
        )
        for (host in list()) if (host.address != address) next.add(host)
        return save(next.take(MAX_ENTRIES))
    }

    fun forget(address: String): List<RecentHost> =
        save(list().filter { it.address != address })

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

    private fun save(hosts: List<RecentHost>): List<RecentHost> {
        val array = JSONArray()
        for (host in hosts) {
            array.put(
                JSONObject()
                    .put("address", host.address)
                    .put("label", host.label)
                    .put("last_used", host.lastUsed),
            )
        }
        prefs.edit().putString(KEY_HOSTS, array.toString()).apply()
        return hosts
    }

    private companion object {
        const val PREFS = "recents"
        const val KEY_HOSTS = "hosts"
        /// Enough to cover a few machines without turning the home screen into
        /// an endless list on a phone.
        const val MAX_ENTRIES = 8
    }
}
