package com.molink.app.store

import com.molink.app.net.ConnectionState
import com.molink.app.net.FailureKind
import com.molink.app.net.NetworkKind

/// A session that exhausted its reconnect budget is not necessarily a dead
/// host: the usual reason is the link it was dialling over. A phone that walks
/// out of a tunnel, turns Wi-Fi back on, or leaves the house for cellular
/// should rebuild that session on its own instead of leaving a card the user
/// has to tap.
///
/// The test is deliberately narrow, because an automatic dial is a side
/// effect nobody asked for:
/// - only `Failed` (a live socket, a reconnect or a manual disconnect owns its
///   own decision);
/// - only an `Offline` failure -- a host that answered with "LAN access off",
///   a wrong address or an unresolvable ID will answer the same way on the new
///   link, and only a person can change that;
/// - never with `needsCode`/`needsTotp`, where another attempt spends a
///   one-time code slot and fails identically;
/// - only when the link is actually usable now and is a *different* link than
///   the one the session failed on, so a stable dead host is not re-dialled on
///   every flap.
object NetworkRetry {

    fun isWorthRetrying(
        state: ConnectionState?,
        failedOn: NetworkKind?,
        now: NetworkKind,
    ): Boolean {
        val failed = state as? ConnectionState.Failed ?: return false
        if (failed.needsCode || failed.needsTotp) return false
        if (failed.kind != FailureKind.Offline) return false
        if (now == NetworkKind.NONE) return false
        if (failedOn == null) return false
        return failedOn != now
    }
}
