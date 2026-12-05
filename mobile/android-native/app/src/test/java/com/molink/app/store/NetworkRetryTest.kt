package com.molink.app.store

import com.molink.app.net.ConnectionState
import com.molink.app.net.FailureKind
import com.molink.app.net.HostSession
import com.molink.app.net.NetworkKind
import org.junit.Assert.assertFalse
import org.junit.Assert.assertTrue
import org.junit.Test

class NetworkRetryTest {

    private fun offline(kind: FailureKind = FailureKind.Offline, message: String = "连不上主机") =
        ConnectionState.Failed(message, kind = kind)

    private fun hostSession() = HostSession(
        session = "s",
        protocol = 1,
        service = "molink",
        version = "0.12.108",
        screenWidth = 640,
        screenHeight = 360,
        tileWidth = 64,
        tileHeight = 36,
        tileCodec = "bgra",
        captureBackend = "synthetic",
        synthetic = true,
        videoMode = "tiles",
        streamCodecs = emptyList(),
        pushSupported = false,
    )

    @Test
    fun `a link change revives an offline session`() {
        assertTrue(NetworkRetry.isWorthRetrying(offline(), NetworkKind.CELLULAR, NetworkKind.WIFI))
        assertTrue(NetworkRetry.isWorthRetrying(offline(), NetworkKind.WIFI, NetworkKind.CELLULAR))
        assertTrue(NetworkRetry.isWorthRetrying(offline(), NetworkKind.NONE, NetworkKind.WIFI))
    }

    @Test
    fun `the same link does not re-dial a dead host`() {
        assertFalse(NetworkRetry.isWorthRetrying(offline(), NetworkKind.WIFI, NetworkKind.WIFI))
    }

    @Test
    fun `a link that is still gone cannot retry`() {
        assertFalse(NetworkRetry.isWorthRetrying(offline(), NetworkKind.WIFI, NetworkKind.NONE))
    }

    @Test
    fun `credentials are not a link problem`() {
        assertFalse(
            NetworkRetry.isWorthRetrying(
                ConnectionState.Failed(
                    "请输入主机屏幕上显示的验证码。",
                    needsCode = true,
                    kind = FailureKind.Unknown,
                ),
                NetworkKind.WIFI,
                NetworkKind.CELLULAR,
            ),
        )
        assertFalse(
            NetworkRetry.isWorthRetrying(
                ConnectionState.Failed(
                    "动态码不正确或已过期。",
                    needsTotp = true,
                    kind = FailureKind.Unknown,
                ),
                NetworkKind.WIFI,
                NetworkKind.CELLULAR,
            ),
        )
    }

    @Test
    fun `a host that answered and refused is not dialled again`() {
        // LAN access switched off, wrong address, ID not in the directory:
        // the answer will be the same on the new link.
        for (kind in listOf(
            FailureKind.AccessDenied,
            FailureKind.HostRefused,
            FailureKind.Directory,
            FailureKind.BadAddress,
        )) {
            assertFalse(NetworkRetry.isWorthRetrying(offline(kind), NetworkKind.CELLULAR, NetworkKind.WIFI))
        }
    }

    @Test
    fun `only a failed card is retried`() {
        assertFalse(
            NetworkRetry.isWorthRetrying(
                ConnectionState.Reconnecting(2, "网络已断开"),
                NetworkKind.CELLULAR,
                NetworkKind.WIFI,
            ),
        )
        assertFalse(
            NetworkRetry.isWorthRetrying(
                ConnectionState.Connected(hostSession()),
                NetworkKind.CELLULAR,
                NetworkKind.WIFI,
            ),
        )
        assertFalse(NetworkRetry.isWorthRetrying(ConnectionState.Idle, NetworkKind.CELLULAR, NetworkKind.WIFI))
        assertFalse(NetworkRetry.isWorthRetrying(null, NetworkKind.CELLULAR, NetworkKind.WIFI))
    }

    @Test
    fun `a failure with no recorded link is left alone`() {
        assertFalse(NetworkRetry.isWorthRetrying(offline(), null, NetworkKind.WIFI))
    }
}
