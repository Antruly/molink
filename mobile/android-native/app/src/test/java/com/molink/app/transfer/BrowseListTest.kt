package com.molink.app.transfer

import org.junit.Assert.assertEquals
import org.junit.Test

class BrowseListTest {

    private fun dir(name: String) = RemoteEntry(name = name, dir = true, size = 0)

    private fun file(name: String, size: Long = 1) =
        RemoteEntry(name = name, dir = false, size = size)

    private val folder = listOf(
        file("apple.txt"),
        dir("Zeta"),
        file("Banana.bin"),
        dir("alpha"),
        file("cherry-2024.log"),
    )

    @Test
    fun `folders come first in both directions`() {
        val asc = BrowseList.arrange(folder, "", BrowseSort.NAME_ASC)
        assertEquals(listOf("alpha", "Zeta", "apple.txt", "Banana.bin", "cherry-2024.log"), asc.map { it.name })

        val desc = BrowseList.arrange(folder, "", BrowseSort.NAME_DESC)
        assertEquals(listOf("Zeta", "alpha", "cherry-2024.log", "Banana.bin", "apple.txt"), desc.map { it.name })
    }

    @Test
    fun `names compare without regard to case`() {
        val names = BrowseList.arrange(
            listOf(file("b"), file("A"), file("C")),
            "",
            BrowseSort.NAME_ASC,
        ).map { it.name }
        assertEquals(listOf("A", "b", "C"), names)
    }

    @Test
    fun `a query keeps folders and files that contain it`() {
        val rows = BrowseList.arrange(folder, "AN", BrowseSort.NAME_ASC)
        assertEquals(listOf("Banana.bin"), rows.map { it.name })

        // "a" matches both folders (alpha, Zeta) plus apple and Banana; the
        // query is trimmed and its case does not matter.
        val loose = BrowseList.arrange(folder, " a ", BrowseSort.NAME_ASC)
        assertEquals(listOf("alpha", "Zeta", "apple.txt", "Banana.bin"), loose.map { it.name })
    }

    @Test
    fun `an empty or unmatched query`() {
        assertEquals(5, BrowseList.arrange(folder, "", BrowseSort.NAME_ASC).size)
        assertEquals(5, BrowseList.arrange(folder, "   ", BrowseSort.NAME_ASC).size)
        assertEquals(0, BrowseList.arrange(folder, "zzz", BrowseSort.NAME_ASC).size)
    }

    @Test
    fun `sort wire round trips and toggles`() {
        assertEquals(BrowseSort.NAME_ASC, BrowseSort.fromWire(null))
        assertEquals(BrowseSort.NAME_ASC, BrowseSort.fromWire("nonsense"))
        assertEquals(BrowseSort.NAME_DESC, BrowseSort.fromWire("name_desc"))
        assertEquals(BrowseSort.NAME_DESC, BrowseSort.NAME_ASC.toggled())
        assertEquals(BrowseSort.NAME_ASC, BrowseSort.NAME_DESC.toggled())
    }
}
