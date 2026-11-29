package com.molink.remote

import android.content.Context
import org.json.JSONArray
import org.json.JSONObject

/**
 * One target the user connected to, as listed under the address field.
 *
 * The verification code is deliberately absent: only the address, the device
 * name learned from the host, and the time of the last use reach the disk.
 */
data class RecentHost(
    /** Bare host, IPv6 without brackets. */
    val address: String,
    val port: Int,
    /** Device name, when a caller knows one; the setup screen only has the
     * address, so it stays empty there. */
    val label: String,
    val lastUsedAtMillis: Long,
) {
    /** `host:port`, bracketed when [address] is an IPv6 literal. */
    val authority: String
        get() = if (address.contains(':')) "[$address]:$port" else "$address:$port"
}

/**
 * The ordering/deduplication rules behind the recent-host list.
 *
 * Kept free of Android types so the JVM tests can run it: the list is newest
 * first, one row per authority (case-insensitive), at most [LIMIT] rows, and
 * malformed entries are dropped instead of failing the whole list.
 */
object RecentHosts {

    const val LIMIT = 12

    /** The row title: the device name when known, the address otherwise. */
    fun displayName(entry: RecentHost): String =
        entry.label.trim().ifEmpty { entry.authority }

    /**
     * The recent-host row: `Device · host:port` once the host reported its
     * name, and just `host:port` before that (the setup screen never knows a
     * name). [displayName] is kept for callers that only want the name.
     */
    fun displayLine(entry: RecentHost): String {
        val name = entry.label.trim()
        return if (name.isEmpty()) entry.authority else "$name · ${entry.authority}"
    }

    /**
     * Drops invalid rows, merges equal authorities (host names are
     * case-insensitive), sorts newest first and cuts the list to [LIMIT].
     */
    fun normalize(entries: List<RecentHost>): List<RecentHost> {
        if (entries.isEmpty()) return emptyList()
        val best = LinkedHashMap<String, RecentHost>()
        for (raw in entries) {
            val entry = raw.copy(
                address = raw.address.trim().removePrefix("[").removeSuffix("]"),
                label = raw.label.trim(),
            )
            if (entry.address.isEmpty() || entry.port !in 1..65535) continue
            val key = entry.authority.lowercase()
            val previous = best[key]
            if (previous == null || entry.lastUsedAtMillis > previous.lastUsedAtMillis) {
                best[key] = entry
            } else if (entry.lastUsedAtMillis == previous.lastUsedAtMillis &&
                previous.label.isEmpty() && entry.label.isNotEmpty()
            ) {
                // Same moment: keep whichever row knows the device name.
                best[key] = entry
            }
        }
        return best.values
            .sortedByDescending { it.lastUsedAtMillis }
            .take(LIMIT)
    }

    /**
     * Records a connection. An existing row's device name survives a connect
     * that has no name yet (the setup screen knows only the address).
     */
    fun record(
        entries: List<RecentHost>,
        address: String,
        port: Int,
        label: String,
        nowMillis: Long,
    ): List<RecentHost> {
        val bare = address.trim().removePrefix("[").removeSuffix("]")
        val authority = RecentHost(bare, port, "", 0).authority.lowercase()
        val previous = entries.firstOrNull { it.authority.lowercase() == authority }
        val mergedLabel = label.trim().ifEmpty { previous?.label.orEmpty() }
        return normalize(entries + RecentHost(bare, port, mergedLabel, nowMillis))
    }

    /** Removes one authority; unknown values are a no-op. */
    fun remove(entries: List<RecentHost>, authority: String): List<RecentHost> {
        val key = authority.trim().lowercase()
        return normalize(entries.filter { it.authority.lowercase() != key })
    }
}

/**
 * SharedPreferences + JSON persistence for [RecentHosts]. The setup screen
 * loads this at start and rewrites it after connecting. `last_address` is
 * still written by the setup screen for compatibility with older builds; the
 * recent list is the new, additive record (and never contains a code).
 */
class RecentHostStore(context: Context) {

    private val prefs = context.applicationContext
        .getSharedPreferences(PREFS, Context.MODE_PRIVATE)

    fun load(): List<RecentHost> = parse(prefs.getString(KEY_RECENT, null))

    fun record(target: HostTarget, label: String = "", nowMillis: Long = System.currentTimeMillis()): List<RecentHost> {
        val next = RecentHosts.record(load(), target.host, target.port, label, nowMillis)
        save(next)
        return next
    }

    fun remove(authority: String): List<RecentHost> {
        val next = RecentHosts.remove(load(), authority)
        save(next)
        return next
    }

    private fun save(entries: List<RecentHost>) {
        prefs.edit().putString(KEY_RECENT, encode(entries)).apply()
    }

    companion object {
        /** Same file the address field already used. */
        private const val PREFS = "molink.android"
        private const val KEY_RECENT = "recent_hosts"

        /** Tolerant parse: anything malformed is skipped, never thrown. */
        fun parse(json: String?): List<RecentHost> {
            if (json.isNullOrBlank()) return emptyList()
            val array = try {
                JSONArray(json)
            } catch (_: Exception) {
                return emptyList()
            }
            val entries = ArrayList<RecentHost>(array.length())
            for (index in 0 until array.length()) {
                val item = array.optJSONObject(index) ?: continue
                val address = item.optString("address", "").trim()
                val port = item.optInt("port", 0)
                if (address.isEmpty() || port !in 1..65535) continue
                entries.add(
                    RecentHost(
                        address = address,
                        port = port,
                        label = item.optString("label", "").trim(),
                        lastUsedAtMillis = item.optLong("lastUsedAtMillis", 0L),
                    ),
                )
            }
            return RecentHosts.normalize(entries)
        }

        fun encode(entries: List<RecentHost>): String {
            val array = JSONArray()
            for (entry in RecentHosts.normalize(entries)) {
                array.put(
                    JSONObject()
                        .put("address", entry.address)
                        .put("port", entry.port)
                        .put("label", entry.label)
                        .put("lastUsedAtMillis", entry.lastUsedAtMillis),
                )
            }
            return array.toString()
        }
    }
}
