package com.molink.app.store

import android.content.Context

/// How the remote picture is placed on the phone screen. Both modes keep the
/// host's aspect ratio: `fit` leaves symmetric bars, `fill` crops the edges of
/// a picture that would otherwise be smaller than the phone.
enum class DisplayMode(val wire: String, val label: String, val hint: String) {
    FIT("fit", "适应屏幕", "保持比例，留出对称黑边，画面完整"),
    FILL("fill", "铺满屏幕", "保持比例，裁掉多余边缘，不留黑边"),
    ;

    companion object {
        fun fromWire(raw: String?): DisplayMode =
            entries.firstOrNull { it.wire == raw } ?: FIT
    }
}

/// Preferences that belong to the app rather than to one host: picture
/// placement, whether the video stream is decoded at all, and whether a file
/// may cross a cellular link. Read once per connection/session, so a change
/// takes effect on the next connection (or immediately for the picture).
class AppSettings(context: Context) {
    private val prefs = context.getSharedPreferences(PREFS, Context.MODE_PRIVATE)

    fun displayMode(): DisplayMode = DisplayMode.fromWire(prefs.getString(KEY_DISPLAY, null))

    fun setDisplayMode(mode: DisplayMode) {
        prefs.edit().putString(KEY_DISPLAY, mode.wire).apply()
    }

    /// True keeps the VP9/H.264 stream and the hardware decoder. False asks the
    /// host for the tile path only, which is what a phone with a poor VP9
    /// decoder falls back to: the picture updates slower but always paints.
    fun streamDecode(): Boolean = prefs.getBoolean(KEY_STREAM, true)

    fun setStreamDecode(enabled: Boolean) {
        prefs.edit().putBoolean(KEY_STREAM, enabled).apply()
    }

    fun wifiOnlyTransfers(): Boolean = prefs.getBoolean(KEY_WIFI_ONLY, false)

    fun setWifiOnlyTransfers(enabled: Boolean) {
        prefs.edit().putBoolean(KEY_WIFI_ONLY, enabled).apply()
    }

    private companion object {
        const val PREFS = "app_settings"
        const val KEY_DISPLAY = "display_mode"
        const val KEY_STREAM = "stream_decode"
        const val KEY_WIFI_ONLY = "wifi_only_transfers"
    }
}
