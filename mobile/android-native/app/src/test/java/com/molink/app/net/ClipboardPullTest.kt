package com.molink.app.net

import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertNull
import org.junit.Assert.assertTrue
import org.junit.Test

class ClipboardPullTest {

    private val chunk = ClipboardPull.CHUNK_BYTES

    @Test
    fun `a small file asks for exactly its size`() {
        val pull = ClipboardPull(id = 3, size = 15)
        assertEquals(ClipboardPull.Range(3, 0, 15), pull.next())
    }

    @Test
    fun `a large file asks in 256 KiB ranges`() {
        val pull = ClipboardPull(id = 1, size = 700_000)
        assertEquals(chunk, pull.next()?.length)
        pull.accept(1, 0, 0, chunk)
        // The next range starts where the last one ended; the length stays at
        // the 256 KiB cap while more than a chunk is left.
        assertEquals(ClipboardPull.Range(1, chunk.toLong(), chunk), pull.next())
    }

    @Test
    fun `the last request stops at the file size`() {
        val pull = ClipboardPull(id = 1, size = chunk + 10L)
        pull.accept(1, 0, 0, chunk)
        assertEquals(ClipboardPull.Range(1, chunk.toLong(), 10), pull.next())
    }

    @Test
    fun `the final chunk completes the pull and leaves no request behind`() {
        val pull = ClipboardPull(id = 2, size = 100)
        assertEquals(ClipboardPull.Reply.Accepted(complete = false), pull.accept(2, 0, 0, 40))
        assertEquals(ClipboardPull.Range(2, 40, 60), pull.next())
        assertEquals(ClipboardPull.Reply.Accepted(complete = true), pull.accept(2, 0, 40, 60))
        assertTrue(pull.done)
        assertNull(pull.next())
    }

    @Test
    fun `the host uri-list text is recognised as a file clipboard`() {
        assertEquals(
            true,
            isFileUriList("file:///home/zwy/a.bin\r\nfile:///home/zwy/b.txt\r\n"),
        )
        assertEquals(true, isFileUriList("copy\nfile:///home/zwy/a.bin"))
        assertEquals(false, isFileUriList("hello world"))
        assertEquals(false, isFileUriList("file:///a\r\nnot a uri"))
        assertEquals(false, isFileUriList(""))
    }

    @Test
    fun `an empty file needs no request at all`() {
        val pull = ClipboardPull(id = 1, size = 0)
        assertTrue(pull.done)
        assertNull(pull.next())
    }

    @Test
    fun `the host reporting a changed clipboard is a refusal, not a short file`() {
        val pull = ClipboardPull(id = 1, size = 4096)
        val reply = pull.accept(1, ClipboardPull.STATUS_CLIPBOARD_CHANGED, 0, 0)
        assertTrue(reply is ClipboardPull.Reply.Refused)
        assertEquals(0L, pull.received)
        assertFalse(pull.done)
    }

    @Test
    fun `a read failure is refused`() {
        val pull = ClipboardPull(id = 1, size = 4096)
        assertTrue(pull.accept(1, ClipboardPull.STATUS_READ_FAILED, 0, 0) is ClipboardPull.Reply.Refused)
    }

    @Test
    fun `an unknown status is refused`() {
        val pull = ClipboardPull(id = 1, size = 4096)
        assertTrue(pull.accept(1, 7, 0, 16) is ClipboardPull.Reply.Refused)
    }

    @Test
    fun `a reply for another id is refused`() {
        val pull = ClipboardPull(id = 4, size = 4096)
        assertTrue(pull.accept(3, 0, 0, 16) is ClipboardPull.Reply.Refused)
    }

    @Test
    fun `a hole in the offset is refused instead of written`() {
        val pull = ClipboardPull(id = 1, size = 4096)
        pull.accept(1, 0, 0, 16)
        assertTrue(pull.accept(1, 0, 64, 16) is ClipboardPull.Reply.Refused)
        assertEquals(16L, pull.received)
    }

    @Test
    fun `an empty chunk at a non-final offset is refused`() {
        val pull = ClipboardPull(id = 1, size = 4096)
        assertTrue(pull.accept(1, 0, 0, 0) is ClipboardPull.Reply.Refused)
    }

    @Test
    fun `a chunk larger than the file is refused`() {
        val pull = ClipboardPull(id = 1, size = 100)
        assertTrue(pull.accept(1, 0, 0, 200) is ClipboardPull.Reply.Refused)
    }
}
