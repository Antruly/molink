package com.molink.app.notify

import com.molink.app.net.ConnectionState
import com.molink.app.net.FailureKind
import com.molink.app.net.HostSession
import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertNotEquals
import org.junit.Assert.assertTrue
import org.junit.Test

class SessionNoticesTest {

    private fun connected(width: Int = 1920, height: Int = 1080) = ConnectionState.Connected(
        HostSession(
            session = "s",
            protocol = 1,
            service = "molink",
            version = "0.12.83",
            screenWidth = width,
            screenHeight = height,
            tileWidth = 64,
            tileHeight = 36,
            tileCodec = "bgra",
            captureBackend = "synthetic",
            synthetic = true,
            videoMode = "tiles",
            streamCodecs = emptyList(),
            pushSupported = false,
        ),
    )

    @Test
    fun `a connected session names its picture size`() {
        val status = noticeStatus(connected())
        assertEquals("已连接 · 1920×1080", status.text)
        assertFalse(status.needsAttention)
        // A host that answered before the first frame has no size yet: the row
        // must not read "0×0".
        assertEquals("已连接", noticeStatus(connected(0, 0)).text)
    }

    @Test
    fun `dialing and reconnecting do not ask for the user`() {
        assertEquals("正在连接…", noticeStatus(ConnectionState.Connecting("正在连接")).text)
        val retry = noticeStatus(ConnectionState.Reconnecting(3, "network"))
        assertEquals("重连中 · 第 3 次", retry.text)
        assertFalse(retry.needsAttention)
        assertFalse(noticeStatus(ConnectionState.Idle).needsAttention)
    }

    @Test
    fun `a refusal is an alert and says which credential it wants`() {
        val plain = noticeStatus(ConnectionState.Failed("主机拒绝了本机的连接"))
        assertEquals("未连接", plain.text)
        assertTrue(plain.needsAttention)

        assertEquals("需要验证码", noticeStatus(ConnectionState.Failed("x", needsCode = true)).text)
        assertEquals(
            "需要动态验证码",
            noticeStatus(ConnectionState.Failed("x", needsCode = true, needsTotp = true)).text,
        )
    }

    @Test
    fun `a broken session names the door that is shut`() {
        val offline = noticeStatus(
            ConnectionState.Failed("连接不上该主机。请确认主机在线…", kind = FailureKind.Offline),
        )
        assertEquals("未连接 · 连不上主机", offline.text)
        assertTrue(offline.needsAttention)

        assertEquals(
            "未连接 · 局域网访问关闭",
            noticeStatus(ConnectionState.Failed("x", kind = FailureKind.AccessDenied)).text,
        )
        assertEquals(
            "未连接 · ID 查不到地址",
            noticeStatus(ConnectionState.Failed("x", kind = FailureKind.Directory)).text,
        )
        assertEquals(
            "未连接 · 地址格式不正确",
            noticeStatus(ConnectionState.Failed("x", kind = FailureKind.BadAddress)).text,
        )
        assertEquals(
            "未连接 · 主机拒绝连接",
            noticeStatus(ConnectionState.Failed("x", kind = FailureKind.HostRefused)).text,
        )
        // The credential the user can supply outranks the generic reason: a
        // host that asks for a code is fixed by typing one, not by its switch.
        assertEquals(
            "需要验证码",
            noticeStatus(
                ConnectionState.Failed("x", needsCode = true, kind = FailureKind.AccessDenied),
            ).text,
        )
    }

    @Test
    fun `the expanded row keeps the full sentence and drops internal tokens`() {
        val row = noticeRow(
            "192.168.2.112:40701",
            "",
            ConnectionState.Failed("请打开主机上的局域网访问。", kind = FailureKind.AccessDenied),
        )
        assertEquals("请打开主机上的局域网访问。", row.detail)
        // The network callback reports "network", which is not copy.
        assertEquals("", noticeStatus(ConnectionState.Reconnecting(2, "network")).detail)
        assertEquals(
            "仍连不上主机",
            noticeStatus(ConnectionState.Reconnecting(2, "仍连不上主机")).detail,
        )
    }

    @Test
    fun `the group header leads with the sessions that need the user`() {
        val live = noticeRow("192.168.2.112:40701", "Desk-A", connected())
        val dead = noticeRow("192.168.2.112:40799", "Desk-B", ConnectionState.Failed("x"))
        assertEquals("2 个会话 · 1 个需要处理", summaryText(listOf(live, dead)))
        assertEquals("2 个会话正在进行，点击返回。", summaryText(listOf(live, live.copy(address = "b"))))
        assertEquals("1 个会话正在进行，点击返回。", summaryText(listOf(live)))
        assertEquals("", summaryText(emptyList()))
    }

    @Test
    fun `a row is titled by its name and falls back to the address`() {
        val named = noticeRow("192.168.2.112:40701", "Desk-A", connected())
        assertEquals("Desk-A", named.title)
        assertEquals("192.168.2.112:40701", named.copy(label = "").title)
    }

    @Test
    fun `the notification id follows the address, not the list position`() {
        assertEquals(noticeId("a:1"), noticeId("a:1"))
        assertNotEquals(noticeId("a:1"), noticeId("a:2"))
        // Open and close actions of one row must not share an id either, or the
        // PendingIntents would replace each other.
        assertNotEquals(noticeId("a:1"), stopId("a:1"))
    }
}
