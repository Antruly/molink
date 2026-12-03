package com.molink.app.store

import android.content.Context

/// The single session the app brings back by itself after a cold start.
///
/// Only the address and the display name are kept: a verification code is a
/// per-connection credential and never reaches disk, so a host that needed one
/// is not remembered here. The home page still lists it under recent hosts.
data class LastSession(val address: String, val label: String)

/// Stores which host was connected when the app was last used, so the next
/// launch can open that socket again instead of asking for the address.
///
/// Written when a session actually reaches the host (not when the user taps
/// connect), cleared when the user ends the session on purpose. An address that
/// never answered is therefore not retried on every launch.
class LastSessionStore(context: Context) {
    private val prefs = context.getSharedPreferences(PREFS, Context.MODE_PRIVATE)

    fun load(): LastSession? {
        val address = prefs.getString(KEY_ADDRESS, null)?.trim().orEmpty()
        if (address.isEmpty()) return null
        val label = prefs.getString(KEY_LABEL, null)?.trim().orEmpty()
        return LastSession(address, label.ifBlank { address })
    }

    fun save(address: String, label: String) {
        val wanted = address.trim()
        if (wanted.isEmpty()) return
        prefs.edit()
            .putString(KEY_ADDRESS, wanted)
            .putString(KEY_LABEL, label.trim().ifBlank { wanted })
            .apply()
    }

    /// Whether a cold start should dial the remembered host at all. Stored
    /// next to the record so turning the feature off leaves the recent list
    /// untouched; turning it back on restores the same host next launch.
    fun autoRestoreEnabled(): Boolean = prefs.getBoolean(KEY_AUTO_RESTORE, true)

    fun setAutoRestore(enabled: Boolean) {
        prefs.edit().putBoolean(KEY_AUTO_RESTORE, enabled).apply()
    }

    fun clear() {
        prefs.edit().remove(KEY_ADDRESS).remove(KEY_LABEL).apply()
    }

    private companion object {
        const val PREFS = "last_session"
        const val KEY_ADDRESS = "address"
        const val KEY_LABEL = "label"
        const val KEY_AUTO_RESTORE = "auto_restore"
    }
}
