package com.molink.app.transfer

import org.json.JSONObject
import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertNull
import org.junit.Assert.assertTrue
import org.junit.Test

class FileErrorsTest {

    @Test fun `a coded refusal names the code and the host's message`() {
        assertEquals(
            "主机返回错误码 channel_off：this session did not negotiate the files channel",
            FileErrors.describe("channel_off", "this session did not negotiate the files channel"),
        )
    }

    @Test fun `a coded refusal without a message explains the code`() {
        assertEquals(
            "主机返回错误码 channel_off（这个会话没有开通文件通道）",
            FileErrors.describe("channel_off", ""),
        )
        assertEquals(
            "主机返回错误码 forbidden_path（主机不允许访问这个位置）",
            FileErrors.describe("forbidden_path", ""),
        )
    }

    @Test fun `an unknown code is still shown verbatim`() {
        assertEquals("主机返回错误码 quota_exceeded", FileErrors.describe("quota_exceeded", " "))
    }

    @Test fun `an old host without a code keeps its message`() {
        assertEquals("无效的路径", FileErrors.describe("", "无效的路径"))
        // A refusal with neither field still says something useful.
        assertEquals("主机拒绝了请求", FileErrors.describe("", ""))
    }

    @Test fun `only file codes count as file errors`() {
        assertTrue(FileErrors.isFileCode("channel_off"))
        assertTrue(FileErrors.isFileCode(" forbidden_path "))
        assertFalse(FileErrors.isFileCode("audio_unavailable"))
        assertFalse(FileErrors.isFileCode(""))
    }

    @Test fun `a reply without a code is not a coded refusal`() {
        val plain = JSONObject().put("type", "file").put("action", "listing").put("ok", false)
        assertNull(FileErrors.from(plain))
        val coded = JSONObject()
            .put("type", "file").put("action", "browse").put("ok", false)
            .put("code", "channel_off").put("message", "no files channel")
        assertEquals("channel_off" to "no files channel", FileErrors.from(coded))
    }
}
