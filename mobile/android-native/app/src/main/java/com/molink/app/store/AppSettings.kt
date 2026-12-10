package com.molink.app.store

import android.content.Context

import com.molink.app.transfer.BrowseSort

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

/// How a finger on the remote picture drives the host pointer. Direct mode is
/// the default on a touch screen: the finger's position is the pointer's
/// position. Trackpad mode moves a local cursor with a relative swipe instead,
/// which is what a small picture or a large desktop needs: the finger never
/// covers the point it is aiming at.
enum class PointerMode(val wire: String, val label: String, val hint: String) {
    DIRECT("direct", "直接指针", "按下手指的位置就是鼠标位置，点哪打哪"),
    TRACKPAD("trackpad", "触控板", "滑动移动指针，轻点单击，长按右键，双指滚动"),
    ;

    companion object {
        fun fromWire(raw: String?): PointerMode =
            entries.firstOrNull { it.wire == raw } ?: DIRECT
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

    fun pointerMode(): PointerMode =
        PointerMode.fromWire(prefs.getString(KEY_POINTER, null))

    fun setPointerMode(mode: PointerMode) {
        prefs.edit().putString(KEY_POINTER, mode.wire).apply()
    }

    /// True keeps the phone's display awake while a session page is on screen.
    /// Watching a remote desktop is not a reading task the system timeout
    /// understands: a 30 s screen-off would blank the picture mid-click. The
    /// flag is scoped to the session page, so the home page and settings sleep
    /// as usual.
    fun keepAwakeInSession(): Boolean = prefs.getBoolean(KEY_KEEP_AWAKE, true)

    fun setKeepAwakeInSession(enabled: Boolean) {
        prefs.edit().putBoolean(KEY_KEEP_AWAKE, enabled).apply()
    }

    /// Which session cards the home page lists: everything or only the ones
    /// with a live socket. Kept here rather than in the page so the choice
    /// survives a process kill, like the other page-level switches.
    fun sessionFilter(): SessionFilter =
        SessionFilter.fromWire(prefs.getString(KEY_SESSION_FILTER, null))

    fun setSessionFilter(filter: SessionFilter) {
        prefs.edit().putString(KEY_SESSION_FILTER, filter.wire).apply()
    }

    /// The directory used to turn a device ID into an address. Empty means
    /// the built-in one; a self-hosted directory keeps its own URL here.
    fun idServer(): String = prefs.getString(KEY_ID_SERVER, "").orEmpty()

    fun setIdServer(url: String) {
        prefs.edit().putString(KEY_ID_SERVER, url.trim()).apply()
    }

    /// True accepts a self-signed certificate from a *self-hosted* HTTPS
    /// directory. The built-in directory is always validated (see
    /// `DirectoryTls`), so this switch cannot weaken the default path.
    fun trustIdServerCert(): Boolean = prefs.getBoolean(KEY_TRUST_ID_CERT, false)

    fun setTrustIdServerCert(enabled: Boolean) {
        prefs.edit().putBoolean(KEY_TRUST_ID_CERT, enabled).apply()
    }

    /// True keeps the host's desktop audio playing while a session page is on
    /// screen. Off means the phone never asks the host for its audio at all,
    /// which also saves the host the capture/mix work.
    fun soundEnabled(): Boolean = prefs.getBoolean(KEY_SOUND, true)

    fun setSoundEnabled(enabled: Boolean) {
        prefs.edit().putBoolean(KEY_SOUND, enabled).apply()
    }

    /// How the file panel orders a folder (name ascending or descending).
    /// Folders stay first either way; see `BrowseList`.
    fun browseSort(): BrowseSort =
        BrowseSort.fromWire(prefs.getString(KEY_BROWSE_SORT, null))

    fun setBrowseSort(sort: BrowseSort) {
        prefs.edit().putString(KEY_BROWSE_SORT, sort.wire).apply()
    }

    private companion object {
        const val PREFS = "app_settings"
        const val KEY_DISPLAY = "display_mode"
        const val KEY_STREAM = "stream_decode"
        const val KEY_WIFI_ONLY = "wifi_only_transfers"
        const val KEY_POINTER = "pointer_mode"
        const val KEY_KEEP_AWAKE = "keep_awake_in_session"
        const val KEY_SESSION_FILTER = "session_filter"
        const val KEY_ID_SERVER = "id_server"
        const val KEY_TRUST_ID_CERT = "trust_id_server_cert"
        const val KEY_SOUND = "sound_playback"
        const val KEY_BROWSE_SORT = "browse_sort"
    }
}
