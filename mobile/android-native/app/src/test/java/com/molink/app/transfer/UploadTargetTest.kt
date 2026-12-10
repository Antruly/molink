package com.molink.app.transfer

import org.junit.Assert.assertEquals
import org.junit.Test

class UploadTargetTest {

    private fun listing(path: String) = RemoteListing(
        path = path,
        parent = "",
        home = "/home/zwy",
        entries = emptyList(),
    )

    @Test
    fun rootsPageHasNoDestination() {
        assertEquals("", UploadTarget.destFor(null))
        assertEquals("", UploadTarget.destFor(listing("")))
        assertEquals("", UploadTarget.destFor(listing("   ")))
    }

    @Test
    fun browsedFolderIsTheDestination() {
        assertEquals(
            "/home/zwy/pictures",
            UploadTarget.destFor(listing("/home/zwy/pictures")),
        )
    }

    @Test
    fun windowsPathIsPassedThrough() {
        assertEquals(
            "C:\\Users\\Docker\\Desktop",
            UploadTarget.destFor(listing("C:\\Users\\Docker\\Desktop")),
        )
    }

    @Test
    fun folderNameIsTheLastSegment() {
        assertEquals("pictures", UploadTarget.folderName("/home/zwy/pictures"))
        assertEquals("pictures", UploadTarget.folderName("/home/zwy/pictures/"))
        assertEquals("Desktop", UploadTarget.folderName("C:\\Users\\Docker\\Desktop"))
        assertEquals("", UploadTarget.folderName(""))
        assertEquals("", UploadTarget.folderName("/"))
    }
}
