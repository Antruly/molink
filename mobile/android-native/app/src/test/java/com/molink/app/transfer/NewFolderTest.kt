package com.molink.app.transfer

import org.junit.Assert.assertEquals
import org.junit.Assert.assertNull
import org.junit.Test

class NewFolderTest {

    @Test
    fun plainNamesAreAccepted() {
        assertNull(NewFolder.invalidReason("2026-12-05 报告"))
        assertNull(NewFolder.invalidReason("backup"))
        assertNull(NewFolder.invalidReason("a.b"))
    }

    @Test
    fun surroundingSpaceIsTrimmedNotRejected() {
        assertNull(NewFolder.invalidReason("  photos  "))
        assertEquals("photos", NewFolder.name("  photos  "))
    }

    @Test
    fun separatorsAreRefused() {
        assertEquals("名称里不能带斜杠", NewFolder.invalidReason("a/b"))
        assertEquals("名称里不能带斜杠", NewFolder.invalidReason("a\\b"))
    }

    @Test
    fun windowsForbiddenCharactersAreRefused() {
        for (bad in listOf("a:b", "a*b", "a?b", "a\"b", "a<b", "a>b", "a|b")) {
            assertEquals(bad, "名称里不能带 : * ? \" < > |", NewFolder.invalidReason(bad))
        }
    }

    @Test
    fun emptyAndDotsOnlyNamesAreRefused() {
        assertEquals("请输入文件夹名称", NewFolder.invalidReason(""))
        assertEquals("请输入文件夹名称", NewFolder.invalidReason("   "))
        assertEquals("名称不能以点开头或结尾", NewFolder.invalidReason(".hidden"))
        assertEquals("名称不能以点开头或结尾", NewFolder.invalidReason("trailing."))
    }

    @Test
    fun reservedDeviceNamesAreRefusedInAnyCaseOrExtension() {
        assertEquals("「CON」是系统保留名称，换一个", NewFolder.invalidReason("con"))
        assertEquals("「CON」是系统保留名称，换一个", NewFolder.invalidReason("Con.txt"))
        assertEquals("「LPT1」是系统保留名称，换一个", NewFolder.invalidReason("lpt1"))
        assertNull(NewFolder.invalidReason("console"))
        assertNull(NewFolder.invalidReason("com10"))
    }

    @Test
    fun controlCharactersAreRefused() {
        assertEquals(
            "名称里不能带控制字符",
            NewFolder.invalidReason("a\tb"),
        )
    }

    @Test
    fun tooLongNamesAreRefused() {
        val long = "a".repeat(NewFolder.MAX_CHARS + 1)
        assertEquals("名称最长 ${NewFolder.MAX_CHARS} 个字", NewFolder.invalidReason(long))
        assertNull(NewFolder.invalidReason("a".repeat(NewFolder.MAX_CHARS)))
    }

    @Test
    fun hostRefusalsAreTranslated() {
        assertEquals(
            "主机没有写入该位置的权限。",
            NewFolder.failureText("could not create the folder: Permission denied"),
        )
        assertEquals(
            "主机的这个位置是只读的。",
            NewFolder.failureText("could not create the folder: Read-only file system"),
        )
        assertEquals(
            "主机磁盘空间不足。",
            NewFolder.failureText("could not create the folder: No space left on device"),
        )
        assertEquals("主机拒绝了请求。", NewFolder.failureText(""))
        assertEquals("invalid folder path", NewFolder.failureText("invalid folder path"))
    }
}
