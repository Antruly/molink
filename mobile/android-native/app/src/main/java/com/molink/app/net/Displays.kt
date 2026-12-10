package com.molink.app.net

/// One screen the host can capture. The host lists them in `welcome.displays`
/// and names the one it captures now with `display_index`; a monitor that is
/// plugged in, unplugged or moved arrives later as another `display` message.
data class HostDisplay(
    val index: Int,
    val name: String,
    val x: Int,
    val y: Int,
    val width: Int,
    val height: Int,
    val primary: Boolean,
) {
    /// What a picker row says: the host's own name when it has one, a numbered
    /// fallback otherwise, then the resolution -- two identical monitors are
    /// told apart by their sizes more often than by a name.
    fun label(): String {
        val title = name.trim().ifEmpty { "显示器 ${index + 1}" }
        return if (width > 0 && height > 0) "$title · ${width}×${height}" else title
    }

    /// The row's badge. The primary screen is what a fresh session starts on,
    /// so it is worth naming; every other screen carries none.
    fun badge(): String = if (primary) "主屏" else ""
}

/// The monitor picker's model. A session only offers a switch when the host
/// sent more than one display; a single-monitor host never grows a picker.
data class DisplayState(
    val displays: List<HostDisplay> = emptyList(),
    val current: Int = 0,
    /// The index this phone asked for and the host has not confirmed yet. The
    /// picked row says "正在切换…" meanwhile, so a slow switch does not read
    /// as a tap that did nothing.
    val pending: Int? = null,
) {
    val switchable: Boolean get() = displays.size > 1

    fun currentDisplay(): HostDisplay? = displays.firstOrNull { it.index == current }

    /// Folds one host answer in. `displays` is null when the message carries
    /// only the new index (`{"type":"display","index":1}`), and `current` is
    /// null when a hotplug message re-sends the list without an index.
    ///
    /// Any answer settles a pending request: the display list is host-wide, so
    /// a switch made from another viewer comes back through the same message.
    fun merge(displays: List<HostDisplay>?, current: Int?): DisplayState =
        DisplayState(
            displays = displays ?: this.displays,
            current = current ?: this.current,
            pending = null,
        )
}
