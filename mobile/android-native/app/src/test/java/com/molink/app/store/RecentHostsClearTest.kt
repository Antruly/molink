package com.molink.app.store

import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertTrue
import org.junit.Test

/// Clearing the recent list is one tap away from a confirmation dialog, so the
/// dialog has to state the two things a user needs before agreeing: how many
/// entries go, and that a pinned host goes with them (a pin is a choice, and
/// silently keeping it would make the cleared page look broken).
class RecentHostsClearTest {
    @Test
    fun noticeCountsEveryEntry() {
        val text = clearRecentsNotice(count = 3, favorites = 0)
        assertTrue(text, text.startsWith("3 个最近连接会从列表移除"))
        assertFalse(text, text.contains("已收藏"))
    }

    @Test
    fun noticeNamesThePinnedOnes() {
        val text = clearRecentsNotice(count = 4, favorites = 2)
        assertTrue(text, text.contains("4 个最近连接"))
        assertTrue(text, text.contains("其中 2 个已收藏"))
    }

    @Test
    fun noticeSaysHowToComeBack() {
        // The list is the only way back to a host on this page, so the dialog
        // has to say that reconnecting means typing the address again.
        assertTrue(clearRecentsNotice(count = 1, favorites = 0).contains("重新输入地址"))
    }

    @Test
    fun emptyListHasNothingToConfirm() {
        assertEquals("最近连接已经是空的。", clearRecentsNotice(count = 0, favorites = 0))
    }
}
