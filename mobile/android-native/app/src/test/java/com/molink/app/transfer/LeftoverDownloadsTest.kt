package com.molink.app.transfer

import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertTrue
import org.junit.Test

class LeftoverDownloadsTest {

    @Test
    fun ourFolderIsRecognisedWithOrWithoutTheTrailingSlash() {
        assertTrue(LeftoverDownloads.isOurFolder("Download/moLink"))
        assertTrue(LeftoverDownloads.isOurFolder("Download/moLink/"))
        assertTrue(LeftoverDownloads.isOurFolder("  Download/moLink/  "))
    }

    @Test
    fun anotherFolderIsNotOurs() {
        assertFalse(LeftoverDownloads.isOurFolder(null))
        assertFalse(LeftoverDownloads.isOurFolder(""))
        assertFalse(LeftoverDownloads.isOurFolder("Download/"))
        assertFalse(LeftoverDownloads.isOurFolder("Download/moLinkBackup/"))
        assertFalse(LeftoverDownloads.isOurFolder("Pictures/moLink/"))
        assertFalse(LeftoverDownloads.isOurFolder("Download/moLink/sub/"))
    }

    @Test
    fun reportNamesUpToThreeFiles() {
        assertEquals("没有未完成的下载", LeftoverDownloads.report(emptyList()))
        assertEquals(
            "已清理 1 个未完成的下载（big.bin）",
            LeftoverDownloads.report(listOf("big.bin")),
        )
        assertEquals(
            "已清理 2 个未完成的下载（big.bin、small.zip）",
            LeftoverDownloads.report(listOf("big.bin", "small.zip")),
        )
    }

    @Test
    fun reportCountsWhatItDoesNotName() {
        assertEquals(
            "已清理 5 个未完成的下载（a.bin、b.bin、c.bin 等 2 个）",
            LeftoverDownloads.report(listOf("a.bin", "b.bin", "c.bin", "d.bin", "e.bin")),
        )
    }
}
