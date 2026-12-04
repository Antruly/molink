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
