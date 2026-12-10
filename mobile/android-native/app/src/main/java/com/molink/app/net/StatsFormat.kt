package com.molink.app.net

import java.util.Locale

/// The toolbar status line is only a couple of hundred pixels wide next to the
/// seven buttons, so the live figures are written as short as they can be
/// while staying unambiguous. Throughput is per second; a megabyte-scale link
/// reads better as "4.0MB/s" than "4124 KB/s".
internal fun formatThroughput(kbps: Int): String =
    if (kbps >= 1024) {
        String.format(Locale.US, "%.1fMB/s", kbps / 1024.0)
    } else {
        "${kbps.coerceAtLeast(0)}KB/s"
    }

/// The session toolbar's live line: the picture size and the throughput the
/// host is currently sending. The welcome may not have arrived yet (no size)
/// or no frame may have landed in the last second (no throughput); those
/// fields read `--` rather than `0`, which would look like a dead link.
internal fun formatLiveStats(width: Int, height: Int, kbps: Int): String {
    val size = if (width > 0 && height > 0) "${width}×${height}" else "--"
    val rate = if (kbps > 0) formatThroughput(kbps) else "--"
    return "$size · $rate"
}
