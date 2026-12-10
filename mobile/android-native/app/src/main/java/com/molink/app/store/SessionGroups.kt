package com.molink.app.store

import com.molink.app.net.ConnectionState

/// The home page can hold several sessions at once. Once there are two, a flat
/// name-sorted list makes the user read every card's status line to find the
/// one that is actually painting; the cards are therefore bucketed by what the
/// socket can do right now and laid out in that order.
///
/// 已连接 first (a picture is there), then 连接中 (dialling or reconnecting
/// with the last frame still on screen), then 未连接 (failed or idle cards that
/// can only be retried or dropped).
enum class SessionBucket(val label: String) {
    LIVE("已连接"),
    DIALING("连接中"),
    OFFLINE("未连接"),
}

object SessionGroups {

    fun bucketOf(state: ConnectionState?): SessionBucket = when (state) {
        is ConnectionState.Connected -> SessionBucket.LIVE
        // A reconnect still holds the socket and the last frame; only the
        // failure state has nothing behind it.
        is ConnectionState.Connecting, is ConnectionState.Reconnecting -> SessionBucket.DIALING
        else -> SessionBucket.OFFLINE
    }

    /// Non-empty buckets in display order. Generic over the item so the page
    /// passes its runtimes while tests pass plain strings; the caller already
    /// sorted within a bucket, so the order inside each list is preserved.
    fun <T> group(
        items: List<Pair<T, ConnectionState?>>,
    ): List<Pair<SessionBucket, List<Pair<T, ConnectionState?>>>> =
        SessionBucket.entries.mapNotNull { bucket ->
            val members = items.filter { bucketOf(it.second) == bucket }
            if (members.isEmpty()) null else bucket to members
        }
}
