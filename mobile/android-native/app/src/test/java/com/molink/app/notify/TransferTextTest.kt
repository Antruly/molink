package com.molink.app.notify

import org.junit.Assert.assertEquals
import org.junit.Assert.assertNotEquals
import org.junit.Assert.assertNull
import org.junit.Assert.assertTrue
import org.junit.Test

class TransferTextTest {

    private fun done(name: String, upload: Boolean = false, detail: String = "已保存到 Download/moLink/$name") =
        FinishedTransfer(name = name, upload = upload, failed = false, detail = detail)

    private fun failed(name: String, upload: Boolean = false, detail: String = "主机长时间没有确认上传，请重试") =
        FinishedTransfer(name = name, upload = upload, failed = true, detail = detail)

    @Test
    fun `a single download names the file and where it went`() {
        val text = transferNoticeText(listOf(done("holiday.bin")))!!
        assertEquals("下载完成 · holiday.bin", text.title)
        assertEquals("已保存到 Download/moLink/holiday.bin", text.text)
    }

    @Test
    fun `a failed upload says what went wrong`() {
        val text = transferNoticeText(listOf(failed("big.bin", upload = true)))!!
        assertEquals("上传失败 · big.bin", text.title)
        assertEquals("主机长时间没有确认上传，请重试", text.text)
    }

    @Test
    fun `a batch is one row and counts the failures`() {
        val text = transferNoticeText(
            listOf(done("a.png"), failed("b.png"), done("c.png", detail = "已保存到 Download/moLink/c.png")),
        )!!
        assertEquals("3 个传输结束 · 1 个失败", text.title)
        // The newest outcome carries the body, so a batch does not hide the file
        // the user is most likely to look for.
        assertEquals("已保存到 Download/moLink/c.png", text.text)
    }

    @Test
    fun `a clean batch does not read as a failure`() {
        val text = transferNoticeText(listOf(done("a.png"), done("b.png")))!!
        assertEquals("2 个传输已完成", text.title)
        assertTrue(text.text.startsWith("已保存到 Download/moLink/"))
    }

    @Test
    fun `a row without a usable detail still explains itself`() {
        assertEquals("已完成", transferNoticeText(listOf(done("x.bin", detail = "")))!!.text)
        assertEquals(
            "传输没有完成，打开文件页可以重试。",
            transferNoticeText(listOf(failed("x.bin", detail = "")))!!.text,
        )
        assertEquals(
            "最后一个：y.bin",
            transferNoticeText(listOf(done("x.png"), done("y.bin", detail = "")))!!.text,
        )
    }

    @Test
    fun `nothing to report when nothing finished`() {
        assertNull(transferNoticeText(emptyList()))
    }

    @Test
    fun `one transfer id per session and none shared with the session rows`() {
        assertEquals(transferNoticeId("10.0.2.2:40701"), transferNoticeId("10.0.2.2:40701"))
        assertNotEquals(transferNoticeId("10.0.2.2:40701"), transferNoticeId("10.0.2.2:40702"))
        // The session row, its two actions and the transfer row must not
        // replace one another in the shade.
        val address = "10.0.2.2:40701"
        val ids = setOf(noticeId(address), stopId(address), retryId(address), transferNoticeId(address))
        assertEquals(4, ids.size)
    }
}
