package com.molink.app.ui

import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertTrue
import org.junit.Test

class SessionInfoTest {

    private fun facts(
        deviceId: String = "",
        uptime: Long = 12 * 60 + 34L,
        screenW: Int = 640,
        screenH: Int = 360,
        displayCount: Int = 1,
        displayIndex: Int = 0,
        codec: String = "vp9",
        fps: Int = 24,
        kbps: Int = 4125,
        latency: Int? = 9,
        applied: String = "均衡 24fps vp9",
    ) = SessionFacts(
        appVersion = "0.12.92",
        androidLabel = "Android 14（SDK 34）",
        phoneModel = "Google sdk_gphone64_x86_64",
        hostName = "Desk-A",
        address = "10.0.2.2:40701",
        deviceId = deviceId,
        stateLabel = "已连接",
        uptimeSeconds = uptime,
        sessionCount = 2,
        sessionLimit = 4,
        screenWidth = screenW,
        screenHeight = screenH,
        displayLabel = "主屏",
        displayIndex = displayIndex,
        displayCount = displayCount,
        codec = codec,
        fps = fps,
        kbps = kbps,
        latencyMs = latency,
        network = "Wi-Fi",
        tier = "自动",
        applied = applied,
        hostService = "moLink Core",
        hostVersion = "0.12.91",
        captureBackend = "x11-shm",
        tileCodec = "deflate-bgra",
        push = true,
        streamCodecs = listOf("vp9", "h264"),
    )

    private fun rows(f: SessionFacts, section: String): Map<String, String> =
        SessionInfo.sections(f).first { it.title == section }.rows.associate { it.label to it.value }

    @Test
    fun `clock pads to hh mm ss`() {
        assertEquals("00:00:00", SessionInfo.clock(0))
        assertEquals("00:12:34", SessionInfo.clock(12 * 60 + 34L))
        assertEquals("01:00:05", SessionInfo.clock(3605))
        assertEquals("27:00:00", SessionInfo.clock(27 * 3600L))
        // A negative length is a state, not a duration; the caller passes -1
        // for "not connected" and must never see a negative clock.
        assertEquals("00:00:00", SessionInfo.clock(-5))
    }

    @Test
    fun `connection section names the host, the address and the length`() {
        val connection = rows(facts(), "连接")
        assertEquals("Desk-A", connection["主机名"])
        assertEquals("10.0.2.2:40701", connection["地址"])
        assertFalse(connection.containsKey("设备 ID"))
        assertEquals("已连接 · 00:12:34", connection["状态"])
        assertEquals("2 / 4 路", connection["本机会话"])
    }

    @Test
    fun `a host without a name is not printed twice`() {
        val unnamed = facts().copy(hostName = "10.0.2.2:40701")
        val connection = rows(unnamed, "连接")
        assertEquals("10.0.2.2:40701", connection["主机"])
        assertFalse(connection.containsKey("主机名"))
        assertFalse(connection.containsKey("地址"))
        // The copied block loses one line too: the name row already carries
        // the address, and support needs the address exactly once.
        val lines = SessionInfo.diagnostics(unnamed).lines()
        assertEquals(7, lines.size)
        assertEquals("主机 10.0.2.2:40701", lines[1])
        assertFalse(lines[2].startsWith("地址"))
    }

    @Test
    fun `a device id address also shows the grouped id`() {
        val connection = rows(facts(deviceId = "HAE-SUP-XRM"), "连接")
        assertEquals("HAE-SUP-XRM", connection["设备 ID"])
    }

    @Test
    fun `picture section reflects the live decoder`() {
        val picture = rows(facts(), "画面")
        assertEquals("640×360", picture["分辨率"])
        assertEquals("vp9", picture["解码"])
        assertEquals("24 fps", picture["帧率"])
        assertEquals("4.0MB/s", picture["码率"])
        // One screen means no monitor row at all.
        assertFalse(picture.containsKey("显示器"))
    }

    @Test
    fun `a multi display host names the current screen with its position`() {
        val picture = rows(facts(displayCount = 2, displayIndex = 1), "画面")
        assertEquals("主屏（2/2）", picture["显示器"])
    }

    @Test
    fun `before the first frame the page says so instead of showing zeros`() {
        val f = facts(codec = "", fps = 0, kbps = 0, latency = null, uptime = -1)
        val picture = rows(f, "画面")
        assertEquals("未开始解码", picture["解码"])
        assertEquals("—", picture["帧率"])
        assertEquals("—", picture["码率"])
        // Not connected: no clock after the state.
        assertEquals("已连接", rows(f, "连接")["状态"])
        assertEquals("测量中", rows(f, "链路")["延迟"])
    }

    @Test
    fun `diagnostics carries the support facts in eight lines`() {
        val text = SessionInfo.diagnostics(facts())
        val lines = text.lines()
        assertEquals(8, lines.size)
        assertTrue(lines[0].startsWith("moLink 0.12.92 · Android 14（SDK 34） · Google"))
        assertTrue(lines[1] == "主机 Desk-A")
        assertTrue(lines[2] == "地址 10.0.2.2:40701")
        assertTrue(lines[3].startsWith("状态 已连接 00:12:34 · 会话 2/4"))
        assertEquals("画面 640×360", lines[4])
        assertTrue(lines[5].startsWith("解码 vp9 · 24 fps · 4.0MB/s · 延迟 9 ms"))
        assertTrue(lines[6].startsWith("网络 Wi-Fi · 画质 自动（主机应用 均衡 24fps vp9）"))
        assertTrue(lines[7].startsWith("主机 moLink Core 0.12.91 · 采集 x11-shm"))
        // The block is meant to be pasted into a report: no credential.
        assertFalse(text.contains("token", ignoreCase = true))
    }

    @Test
    fun `diagnostics names the device id when the address is one`() {
        val text = SessionInfo.diagnostics(
            facts(deviceId = "HAE-SUP-XRM").copy(address = "HAE-SUP-XRM"),
        )
        assertTrue(text.lines()[2] == "地址 HAE-SUP-XRM · 设备 ID HAE-SUP-XRM")
    }

    @Test
    fun `unknown codec and missing backend fall back to plain copy`() {
        val f = facts(codec = "", fps = 0, kbps = 0, latency = null, uptime = -1)
            .copy(hostService = "", hostVersion = "", captureBackend = "", tileCodec = "", push = false)
        val host = rows(f, "主机")
        assertEquals("—", host["版本"])
        assertEquals("—", host["采集"])
        assertEquals("—", host["瓦片编码"])
        assertEquals("关", host["帧推送"])
        assertTrue(SessionInfo.diagnostics(f).contains("解码 未开始解码 · 帧率 — · — · 延迟 测量中"))
    }
}
