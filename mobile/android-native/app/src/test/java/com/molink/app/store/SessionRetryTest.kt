package com.molink.app.store

import com.molink.app.net.ConnectionState
import com.molink.app.net.HostSession
import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertTrue
import org.junit.Test

class SessionRetryTest {

    private fun hostSession() = HostSession(
        session = "s",
        protocol = 1,
        service = "molink",
        version = "0.12.107",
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
    fun `only a failed card is retried by the batch button`() {
        assertTrue(SessionRetry.isRetryable(ConnectionState.Failed("主机不在线")))
        // A dialling card already owns a job; a second connect() would race it.
        assertFalse(SessionRetry.isRetryable(ConnectionState.Connecting("正在连接")))
        assertFalse(SessionRetry.isRetryable(ConnectionState.Reconnecting(2, "网络已断开")))
        assertFalse(SessionRetry.isRetryable(ConnectionState.Connected(hostSession())))
        assertFalse(SessionRetry.isRetryable(ConnectionState.Idle))
        assertFalse(SessionRetry.isRetryable(null))
    }

    @Test
    fun `the label carries the count`() {
        assertEquals("重试失败 · 1", SessionRetry.label(1))
        assertEquals("重试失败 · 3", SessionRetry.label(3))
    }
}
