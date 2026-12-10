package com.molink.app.net

import android.content.Context
import android.net.ConnectivityManager
import android.net.Network
import android.net.NetworkCapabilities
import android.util.Log
import kotlinx.coroutines.flow.MutableStateFlow
import kotlinx.coroutines.flow.StateFlow
import kotlinx.coroutines.flow.asStateFlow

/// Tracks the transport of the default network (Wi-Fi, cellular, ...) so the
/// session can adapt its picture policy when the phone moves between them.
/// The callback also fires when the default network is lost, which is the
/// moment `NONE` becomes true; the connection's own silence watchdog handles
/// the socket, this class only classifies the link.
class NetworkMonitor(context: Context) {
    private val manager =
        context.getSystemService(Context.CONNECTIVITY_SERVICE) as ConnectivityManager

    private val _kind = MutableStateFlow(currentKind())
    val kind: StateFlow<NetworkKind> = _kind.asStateFlow()

    private val callback = object : ConnectivityManager.NetworkCallback() {
        override fun onCapabilitiesChanged(
            network: Network,
            capabilities: NetworkCapabilities,
        ) {
            publish(classify(capabilities))
        }

        override fun onLost(network: Network) {
            // Another network may already be default; re-read instead of
            // assuming the phone went offline.
            publish(currentKind())
        }

        override fun onAvailable(network: Network) {
            publish(currentKind())
        }
    }

    init {
        runCatching { manager.registerDefaultNetworkCallback(callback) }
            .onFailure { Log.w(TAG, "network callback unavailable: ${it.message}") }
    }

    fun close() {
        runCatching { manager.unregisterNetworkCallback(callback) }
    }

    private fun publish(kind: NetworkKind) {
        if (_kind.value != kind) {
            Log.i(TAG, "network ${_kind.value.label} -> ${kind.label}")
            _kind.value = kind
        }
    }

    private fun currentKind(): NetworkKind {
        val caps = runCatching { manager.getNetworkCapabilities(manager.activeNetwork) }
            .getOrNull() ?: return NetworkKind.NONE
        return classify(caps)
    }

    private fun classify(caps: NetworkCapabilities): NetworkKind = when {
        caps.hasTransport(NetworkCapabilities.TRANSPORT_WIFI) -> NetworkKind.WIFI
        caps.hasTransport(NetworkCapabilities.TRANSPORT_ETHERNET) -> NetworkKind.ETHERNET
        caps.hasTransport(NetworkCapabilities.TRANSPORT_CELLULAR) -> NetworkKind.CELLULAR
        caps.hasCapability(NetworkCapabilities.NET_CAPABILITY_INTERNET) -> NetworkKind.OTHER
        else -> NetworkKind.NONE
    }

    private companion object {
        const val TAG = "MolinkNetwork"
    }
}
