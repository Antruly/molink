package com.molink.app.transfer

/// Speed and time-left for a running transfer.
///
/// The queue already receives a progress reading for every downloaded chunk
/// and every upload acknowledgement; those readings are all a rate needs, so
/// the arithmetic lives here (pure, unit-tested) and the socket thread only
/// feeds readings in. One place decides how a rate is smoothed, how a second
/// reading turns into seconds left, and how both read on the row.
object TransferRate {

    /// One progress reading: how many bytes were done, and when.
    data class Sample(val atMs: Long, val done: Long)

    /// Bytes per second between two readings. Zero when no time passed (two
    /// acknowledgements inside one millisecond) or nothing moved, so a stalled
    /// transfer is never shown a speed it no longer has.
    fun bytesPerSecond(previous: Sample, current: Sample): Long {
        val elapsed = current.atMs - previous.atMs
        if (elapsed <= 0L) return 0L
        val moved = current.done - previous.done
        if (moved <= 0L) return 0L
        return moved * 1000L / elapsed
    }

    /// Smooth a fresh reading into the speed already on screen. A single chunk
    /// timed right after a garbage collection, or an upload ack that covers
    /// four chunks at once, would otherwise swing the number the user reads;
    /// a quarter weight settles within a few ticks and still follows a real
    /// change of link (Wi-Fi to cellular) within a second or two.
    ///
    /// A tick with no movement decays the old number instead of keeping it: a
    /// transfer that stopped moving should lose its speed, not advertise the
    /// speed it had a minute ago.
    fun smoothed(previousBps: Long, currentBps: Long): Long = when {
        previousBps <= 0L -> currentBps
        currentBps <= 0L -> previousBps * 3 / 4
        else -> (previousBps * 3 + currentBps) / 4
    }

    /// Seconds left at this speed, or -1 when there is nothing to say (unknown
    /// size, no speed yet). Rounded up: "剩余 0秒" while a minute of bytes is
    /// still coming is worse than one second of optimism.
    fun etaSeconds(size: Long, done: Long, bps: Long): Long {
        if (size <= 0L || bps <= 0L) return -1L
        val left = size - done
        if (left <= 0L) return 0L
        return (left + bps - 1) / bps
    }

    /// "1.2 MB/s", in the same units the row gives byte counts in.
    fun speedLabel(bps: Long): String = when {
        bps <= 0L -> ""
        bps >= 1L shl 30 -> "%.1f GB/s".format(bps.toDouble() / (1L shl 30))
        bps >= 1L shl 20 -> "%.1f MB/s".format(bps.toDouble() / (1L shl 20))
        bps >= 1L shl 10 -> "%.0f KB/s".format(bps.toDouble() / (1L shl 10))
        else -> "$bps B/s"
    }

    /// "剩余 1分05秒" / "剩余 12秒" / "剩余 2小时03分"; empty when unknown. Seconds
    /// are padded so the label does not change width every tick.
    fun etaLabel(seconds: Long): String = when {
        seconds < 0L -> ""
        seconds < 60L -> "剩余 ${seconds}秒"
        seconds < 3600L -> "剩余 ${seconds / 60}分%02d秒".format(seconds % 60)
        else -> "剩余 ${seconds / 3600}小时%02d分".format((seconds % 3600) / 60)
    }
}
