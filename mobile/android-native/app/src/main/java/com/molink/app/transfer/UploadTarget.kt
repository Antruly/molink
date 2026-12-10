package com.molink.app.transfer

/// Where a picked upload should land.
///
/// The panel browses the host's real folders, so the folder on screen is the
/// folder the user means. Passing it as `dest` keeps a file from disappearing
/// into the host's own per-device/per-day folder while the list still shows the
/// folder the user opened. An empty request (the volume roots page, where no
/// folder is open yet) leaves the choice to the host.
object UploadTarget {

    /// Absolute host path of the folder being browsed, or "" when the panel is
    /// showing the volume list. The wire format uses the host's separator, so
    /// the value is passed through untouched.
    fun destFor(listing: RemoteListing?): String = listing?.path?.trim().orEmpty()

    /// Last segment of a host path, for the panel's copy ("保存到 <name>").
    /// Both separators are handled because the same client talks to Linux and
    /// Windows hosts.
    fun folderName(dest: String): String {
        val trimmed = dest.trim().trimEnd('/', '\\')
        if (trimmed.isEmpty()) return ""
        val cut = maxOf(trimmed.lastIndexOf('/'), trimmed.lastIndexOf('\\'))
        return trimmed.substring(cut + 1)
    }
}
