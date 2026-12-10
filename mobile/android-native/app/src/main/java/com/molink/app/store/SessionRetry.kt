package com.molink.app.store

import com.molink.app.net.ConnectionState

/// One tap that restarts every session that has nothing left behind it.
///
/// A link outage fails all the cards at once, and a dead host's retry loop
/// stops after its backoff budget: the user would otherwise tap 重试 once per
/// card. Only a `Failed` state is covered -- `Connecting` and `Reconnecting`
/// already own a job, so calling connect() again would open a second socket
/// over the same runtime, and a `Connected` card has nothing to retry.
object SessionRetry {

    fun isRetryable(state: ConnectionState?): Boolean = state is ConnectionState.Failed

    /// "重试失败 · 2" -- the count tells the user the tap covers more than the
    /// card they happened to be looking at.
    fun label(count: Int): String = "重试失败 · $count"
}
