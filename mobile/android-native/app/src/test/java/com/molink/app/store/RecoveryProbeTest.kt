package com.molink.app.store

import com.molink.app.net.ConnectionState
import com.molink.app.net.FailureKind
import com.molink.app.net.HostSession
import com.molink.app.net.NetworkKind
import org.junit.Assert.assertEquals
import org.junit.Assert.assertTrue
import org.junit.Test

class RecoveryProbeTest {

    private fun offline(kind: FailureKind = FailureKind.Offline) =
        ConnectionState.Failed("连不上主机", kind = kind)

    private fun hostSession() = HostSession(
        session = "s",
        protocol = 1,
        service = "molink",
        version = "0.12.109",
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
    fun `an offline session on a live link is probed`() {
        assertEquals(RecoveryProbe.Step.Probe, RecoveryProbe.step(offline(), NetworkKind.WIFI))
        assertEquals(RecoveryProbe.Step.Probe, RecoveryProbe.step(offline(), NetworkKind.CELLULAR))
        assertEquals(RecoveryProbe.Step.Probe, RecoveryProbe.step(offline(), NetworkKind.ETHERNET))
    }

    @Test
    fun `a phone without a link waits without spending the budget`() {
        assertEquals(RecoveryProbe.Step.Wait, RecoveryProbe.step(offline(), NetworkKind.NONE))
    }

    @Test
    fun `credentials are not a reachability problem`() {
        assertEquals(
            RecoveryProbe.Step.Stop,
            RecoveryProbe.step(
                ConnectionState.Failed("请输入验证码。", needsCode = true),
                NetworkKind.WIFI,
            ),
        )
        assertEquals(
            RecoveryProbe.Step.Stop,
            RecoveryProbe.step(
                ConnectionState.Failed("动态码不正确。", needsTotp = true),
                NetworkKind.WIFI,
            ),
        )
    }

    @Test
    fun `a host that answered keeps its answer`() {
        for (kind in listOf(
            FailureKind.AccessDenied,
            FailureKind.HostRefused,
            FailureKind.Directory,
            FailureKind.BadAddress,
            FailureKind.Unknown,
        )) {
            assertEquals(
                RecoveryProbe.Step.Stop,
                RecoveryProbe.step(offline(kind), NetworkKind.WIFI),
            )
        }
    }

    @Test
    fun `only a failed card is probed`() {
        assertEquals(RecoveryProbe.Step.Stop, RecoveryProbe.step(null, NetworkKind.WIFI))
        assertEquals(RecoveryProbe.Step.Stop, RecoveryProbe.step(ConnectionState.Idle, NetworkKind.WIFI))
        assertEquals(
            RecoveryProbe.Step.Stop,
            RecoveryProbe.step(ConnectionState.Connecting("正在连接…"), NetworkKind.WIFI),
        )
        assertEquals(
            RecoveryProbe.Step.Stop,
            RecoveryProbe.step(ConnectionState.Reconnecting(3, "网络已断开"), NetworkKind.WIFI),
        )
        assertEquals(
            RecoveryProbe.Step.Stop,
            RecoveryProbe.step(ConnectionState.Connected(hostSession()), NetworkKind.WIFI),
        )
    }

    @Test
    fun `the probe gap grows and is capped`() {
        assertEquals(15_000L, RecoveryProbe.intervalMs(0))
        assertEquals(30_000L, RecoveryProbe.intervalMs(1))
        assertEquals(60_000L, RecoveryProbe.intervalMs(2))
        assertEquals(120_000L, RecoveryProbe.intervalMs(3))
        assertEquals(240_000L, RecoveryProbe.intervalMs(4))
        assertEquals(240_000L, RecoveryProbe.intervalMs(12))
    }

    @Test
    fun `the budget is small and bounded`() {
        assertTrue(RecoveryProbe.MAX_PROBES in 3..6)
        assertEquals(2_000, RecoveryProbe.PROBE_TIMEOUT_MS)
    }

    @Test
    fun `the card says when the next probe is due`() {
        assertEquals(
            "等待主机恢复 · 15 秒后自动探测（第 1/5 次）",
            RecoveryStatus(running = true, probes = 0, nextAtMs = 50_000).note(35_000),
        )
        assertEquals(
            "等待主机恢复 · 60 秒后自动探测（第 3/5 次）",
            RecoveryStatus(running = true, probes = 2, nextAtMs = 160_000).note(100_000),
        )
        // Rounding up keeps a probe that is 400 ms away from flashing "1 秒后".
        assertEquals(
            "等待主机恢复 · 1 秒后自动探测（第 1/5 次）",
            RecoveryStatus(running = true, probes = 0, nextAtMs = 1_400).note(1_000),
        )
    }

    @Test
    fun `a probe that is due and one that stopped say so`() {
        assertEquals(
            "正在探测主机（第 1/5 次）…",
            RecoveryStatus(running = true, probes = 0, nextAtMs = 50_000).note(50_100),
        )
        assertEquals(null, RecoveryStatus().note(0))
        val spent = RecoveryStatus(probes = RecoveryProbe.MAX_PROBES, spent = true)
        val note = spent.note(0).orEmpty()
        assertTrue(note.contains("自动探测已停止"))
        assertTrue(note.contains("重试"))
    }
}
