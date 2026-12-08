package com.molink.app.ui

import com.molink.app.net.formatThroughput

/// The two live figures the session toolbar always shows: the picture size and
/// the bitrate. Both come from the session state, and both may legitimately be
/// missing -- the welcome may not have arrived, or no frame has been counted
/// yet -- so the toolbar prints `--` instead of hiding the field. A missing
/// number that silently disappears reads as "the app forgot", while a dash
/// reads as "not measured yet".
///
/// Pure formatting, so the fallback rules are testable on the JVM and the
/// composable stays a thin wrapper.
internal object ToolbarStats {
    fun resolution(width: Int, height: Int): String =
        if (width > 0 && height > 0) "${width}×${height}" else "--"

    fun bitrate(kbps: Int): String = if (kbps > 0) formatThroughput(kbps) else "--"

    /// The toolbar's status column is only ~92 dp wide beside the buttons, so
    /// the two figures stay on their own lines and carry no labels: the
    /// picture size reads as a resolution and the transfer rate as a rate.
    /// `1920×1080 · 30fps\n4.0MB/s`, or `--` for a value the session has not
    /// reported yet. The fps segment is dropped when unknown (a tile host has
    /// no frame rate), but the two fields this toolbar exists to show are
    /// always present, even as dashes.
    fun line(width: Int, height: Int, kbps: Int, fps: Int): String {
        val fpsText = if (fps > 0) " · ${fps}fps" else ""
        return "${resolution(width, height)}$fpsText\n${bitrate(kbps)}"
    }
}
