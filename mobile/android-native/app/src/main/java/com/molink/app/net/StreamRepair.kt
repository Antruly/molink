package com.molink.app.net

/// A picture that stopped updating is not always a dead session.
///
/// When the host pushes a video stream (`video_push`), the socket can stay
/// perfectly healthy — pings answered, viewer stats sent — while the encoder
/// stops producing frames: the host's capture hit a secure desktop or a
/// display that went to sleep, the encoder restarted after a rollback, or the
/// stream broke its reference chain. The phone then keeps the last decoded
/// frame on screen with no hint, which reads as a frozen app.
///
/// One `request-keyframe` re-anchors the stream, so the repair is cheap and
/// worth repeating, but not forever: a host whose capture is gone would be
/// asked once per second for the whole session. The policy below keeps the
/// cadence at one ask every few seconds and stops after a bounded number of
/// them, leaving the banner in place for the person to act on.
object StreamRepair {

    /// Whole seconds without a new painted frame before the picture counts as
    /// stalled. The host keeps a slow cadence even on a static desktop (~2
    /// fps), and a fresh keyframe after a reconnect takes about a second, so
    /// three seconds is above both.
    const val IDLE_SECONDS = 3

    /// One ask per gap. The stats loop ticks every second, and the host needs
    /// time to encode and deliver a full-screen keyframe.
    const val ASK_INTERVAL_MS = 3_000L

    /// Eight asks span roughly 24 s. After that the host is not merely slow;
    /// keep the banner but stop spending the request every few seconds.
    const val MAX_ASKS = 8

    /// Count the seconds the picture has not moved, for the stall policy.
    /// A page that is not on screen is not a stalled picture: the host was
    /// told to stop pushing, so its counter restarts at zero instead of
    /// carrying the hidden minutes into the first tick after a return (which
    /// used to pop the repair banner and spend an ask half a second in).
    fun idleSeconds(watching: Boolean, painted: Long, sinceStats: Long, previous: Int): Int =
        when {
            !watching -> 0
            painted == sinceStats -> previous + 1
            else -> 0
        }

    /// True when the picture on screen came from the decoder and it has not
    /// changed for long enough to be a stall rather than a static desktop.
    ///
    /// `streamPath` is the newest source: a host that moved this viewer back
    /// to tiles (the 无损 preset) paints BGRA frames instead, and those do not
    /// need keyframe repair even though the decoder counter is still non-zero
    /// from the stream that ran before.
    fun stalled(streamPath: Boolean, streamPainted: Long, idleSeconds: Int): Boolean =
        streamPath && streamPainted > 0L && idleSeconds >= IDLE_SECONDS

    /// Whether this tick should send a keyframe request.
    fun shouldAsk(
        connected: Boolean,
        watching: Boolean,
        stalled: Boolean,
        sinceAskMs: Long,
        asks: Int,
    ): Boolean {
        // A page that is not on screen has no picture to repair and the host
        // is not pushing anyway (the watch lease is off); a connection that is
        // reconnecting already asks for a keyframe when it comes back.
        if (!connected || !watching || !stalled) return false
        if (asks >= MAX_ASKS) return false
        return sinceAskMs >= ASK_INTERVAL_MS
    }
}
