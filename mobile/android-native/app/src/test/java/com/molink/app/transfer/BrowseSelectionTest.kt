package com.molink.app.transfer

import org.junit.Assert.assertEquals
import org.junit.Assert.assertNull
import org.junit.Test

class BrowseSelectionTest {

    private fun file(name: String, size: Long = 1) = RemoteEntry(name = name, dir = false, size = size)
    private fun dir(name: String) = RemoteEntry(name = name, dir = true, size = 0)

    @Test
    fun toggleAddsAndRemovesAFile() {
        val one = BrowseSelection.toggle(emptySet(), file("a.bin"))
        assertEquals(setOf("a.bin"), one)
        assertEquals(emptySet<String>(), BrowseSelection.toggle(one, file("a.bin")))
    }

    @Test
    fun foldersNeverEnterTheSelection() {
        assertEquals(emptySet<String>(), BrowseSelection.toggle(emptySet(), dir("pictures")))
        assertEquals(setOf("a.bin"), BrowseSelection.toggle(setOf("a.bin"), dir("pictures")))
    }

    @Test
    fun selectAllSkipsFolders() {
        val rows = listOf(dir("pictures"), file("a.bin"), file("b.bin"))
        assertEquals(
            setOf("a.bin", "b.bin"),
            BrowseSelection.selectAll(emptySet(), rows),
        )
    }

    @Test
    fun selectAllKeepsWhatWasAlreadyChosen() {
        val rows = listOf(file("a.bin"), file("b.bin"))
        assertEquals(
            setOf("c.bin", "a.bin", "b.bin"),
            BrowseSelection.selectAll(setOf("c.bin"), rows),
        )
    }

    @Test
    fun chosenFollowsTheFolderOrderAndSkipsFolders() {
        val entries = listOf(dir("pictures"), file("b.bin"), file("a.bin"))
        assertEquals(
            listOf("b.bin", "a.bin"),
            BrowseSelection.chosen(entries, setOf("a.bin", "b.bin", "pictures")).map { it.name },
        )
    }

    @Test
    fun aNameThatIsGoneIsNotQueued() {
        assertEquals(
            emptyList<String>(),
            BrowseSelection.chosen(listOf(file("a.bin")), setOf("stale.bin")).map { it.name },
        )
    }

    @Test
    fun batchWordingNamesTheCountButASingleFileSaysNothing() {
        assertNull(DownloadBatch.notice(0))
        assertNull(DownloadBatch.notice(1))
        assertEquals("已加入 3 个下载任务，按顺序下载。", DownloadBatch.notice(3))
    }
}
