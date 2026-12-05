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

/// What the home page's failed card says about the background probe. The
/// connection publishes it so the card can show the same clock the probe
/// actually waits on, instead of guessing from the failure message.
data class RecoveryStatus(
    /// A probe is scheduled and the loop is waiting for it.
    val running: Boolean = false,
    /// Probes already attempted; the next one is number `probes + 1`.
    val probes: Int = 0,
    /// `elapsedRealtime()` when the next probe fires, while `running`.
    val nextAtMs: Long = 0,
    /// Every probe was spent without reaching the host: the card now waits
    /// for a person or a network change.
    val spent: Boolean = false,
)

/// The one line a failed card adds while it is being watched. `null` means
/// there is nothing to say (the session is not in the probe path at all).
fun RecoveryStatus.note(nowMs: Long): String? {
    if (spent) {
        return "自动探测已停止（${RecoveryProbe.MAX_PROBES} 次都没连上）；可点「重试」再试一次。"
    }
    if (!running) return null
    val attempt = (probes + 1).coerceAtMost(RecoveryProbe.MAX_PROBES)
    // Round up: "0 秒后" for a probe that is still a few hundred ms away
    // reads like a stuck counter.
    val left = ((nextAtMs - nowMs + 999) / 1000).coerceAtLeast(0)
    return if (left > 0) {
        "等待主机恢复 · $left 秒后自动探测（第 $attempt/${RecoveryProbe.MAX_PROBES} 次）"
    } else {
        "正在探测主机（第 $attempt/${RecoveryProbe.MAX_PROBES} 次）…"
    }
}
