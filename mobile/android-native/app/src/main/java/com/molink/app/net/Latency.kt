package com.molink.app.net

/// The host echoes a `ping`'s `t` (our epoch-millisecond stamp) in its `pong`,
/// so the round trip needs no shared clock. A reply that is missing, negative
/// or absurd (a stale answer after the device slept, a clock jump) is not a
/// link measurement and must not be shown as one.
internal fun rttFromEcho(echoMs: Long, nowMs: Long): Int? {
    if (echoMs <= 0L) return null
    val delta = nowMs - echoMs
    if (delta < 0L || delta > MAX_RTT_MS) return null
    return delta.toInt()
}

/// One slow pong must not repaint a healthy link as broken; the smoothed value
/// still follows a real degradation within a few samples. The +2 rounds to the
/// nearest millisecond instead of always truncating.
internal fun smoothRtt(previous: Int?, sample: Int): Int =
    if (previous == null) sample else (previous * 3 + sample + 2) / 4

/// Above this the "answer" is more likely a clock jump or a queued reply than a
/// usable round trip; the silence watchdog would have fired long before.
internal const val MAX_RTT_MS = 5_000L

/// Where the latency number on the toolbar changes colour. Wi-Fi to a nearby
/// host stays green; a distant link or a congested hotspot turns amber, and
/// anything a finger tap would feel is red.
internal fun latencyTier(ms: Int): Int = when {
    ms <= 80 -> 0
    ms <= 250 -> 1
    else -> 2
}
