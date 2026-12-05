package com.molink.app.store

import com.molink.app.net.ConnectionState
import com.molink.app.net.FailureKind
import com.molink.app.net.NetworkKind

/// A failed session that stays on the same link still has one recoverable
/// cause: the path to the host went away and came back while the phone's own
/// Wi-Fi/cellular link never changed (a router reboot, a host that finished
/// restarting, a VPN that dropped and returned). [NetworkRetry] covers the
/// phone moving between links; this policy covers "nothing about the phone
/// changed, the host just became reachable again".
///
/// The card must not become a retry storm, so the session is not re-dialled
/// blindly: a bare TCP connect to the host's address is the cheap probe, and
/// only a successful one starts a real reconnect. The gap grows so a host
/// that is off for a while is touched a handful of times and then left alone
/// until a person or a link change acts.
object RecoveryProbe {

    enum class Step {
        /// The state or failure is one only a person can fix; stop probing.
        Stop,
        /// Worth probing, but there is no link to do it over yet.
        Wait,
        /// Probe the host now.
        Probe,
    }

    fun step(state: ConnectionState?, network: NetworkKind): Step {
        val failed = state as? ConnectionState.Failed ?: return Step.Stop
        if (failed.needsCode || failed.needsTotp) return Step.Stop
        if (failed.kind != FailureKind.Offline) return Step.Stop
        // A phone with no link has nothing to probe; the budget is kept for
        // the moment the link returns.
        if (network == NetworkKind.NONE) return Step.Wait
        return Step.Probe
    }

    /// Wait before probe `index` (0-based): 15 s, 30 s, 1 min, 2 min, 4 min.
    fun intervalMs(index: Int): Long {
        val base = 15_000L shl index.coerceIn(0, 4)
        return base.coerceAtMost(MAX_INTERVAL_MS)
    }

    /// Five probes span roughly eight minutes. After that the card waits for
    /// a person or a link change instead of waking the radio forever.
    const val MAX_PROBES = 5
    const val PROBE_TIMEOUT_MS = 2_000
    private const val MAX_INTERVAL_MS = 240_000L
}
