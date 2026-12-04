package com.molink.app.net

import org.junit.Assert.assertEquals
import org.junit.Assert.assertTrue
import org.junit.Test

/// The public directory endpoint answers in four shapes that must each reach
/// the user as different copy: a hit, an offline/unknown device (404), a busy
/// server (429/503) and a malformed body.
class DirectoryReplyTest {
    @Test
    fun hitCarriesHostPortAndVersion() {
        val reply = DirectoryLookup.parseReply(
            200,
            """{"type":"device","id":"F2WKSE44Y","online":true,"host":"203.0.113.7","port":28418,"version":"0.12.58"}""",
        )
        assertEquals(DirectoryResult.Found("203.0.113.7", 28418, "0.12.58"), reply)
    }

    @Test
    fun offlineDeviceIsNotRetried() {
        val reply = DirectoryLookup.parseReply(
            404,
            """{"code":"device_offline","message":"device not found or offline","type":"error"}""",
        )
        assertTrue(reply is DirectoryResult.Failed)
        reply as DirectoryResult.Failed
        assertEquals(false, reply.retryable)
        assertTrue(reply.message.contains("找不到这个设备 ID"))
        // A hostname typed into the ID box gets a way out instead of a dead end.
        assertTrue(reply.message.contains("myhost:28418"))
    }

    @Test
    fun rateLimitAndOutageAreRetryable() {
        val busy = DirectoryLookup.parseReply(429, """{"code":"rate_limited"}""")
        val down = DirectoryLookup.parseReply(503, """{"code":"database_unavailable"}""")
        assertTrue((busy as DirectoryResult.Failed).retryable)
        assertTrue((down as DirectoryResult.Failed).retryable)
        assertTrue(busy.message.contains("频繁"))
    }

    @Test
    fun malformedHitIsRefused() {
        assertEquals(
            DirectoryResult.Failed("ID 服务器返回的内容无法识别，请稍后再试。"),
            DirectoryLookup.parseReply(200, "not json"),
        )
        assertEquals(
            DirectoryResult.Failed("ID 服务器没有给出这台设备的地址，请确认主机在线后重试。"),
            DirectoryLookup.parseReply(
                200,
                """{"type":"device","online":true,"host":"","port":0}""",
            ),
        )
    }

    @Test
    fun unknownStatusNamesTheCode() {
        val reply = DirectoryLookup.parseReply(500, "{}") as DirectoryResult.Failed
        assertTrue(reply.message.contains("HTTP 500"))
        assertTrue(reply.retryable)
    }
}
