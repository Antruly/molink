package com.molink.app.ui

import org.junit.Assert.assertFalse
import org.junit.Assert.assertTrue
import org.junit.Test

class PanelLayoutTest {
    @Test
    fun landscapePhoneSplits() {
        // 393 x 851 dp portrait, 851 x 393 dp landscape on the same phone.
        assertTrue(PanelLayout.twoColumns(851, 393))
    }

    @Test
    fun portraitPhoneKeepsOneColumn() {
        assertFalse(PanelLayout.twoColumns(393, 851))
    }

    @Test
    fun tabletTallEnoughKeepsOneColumn() {
        // 800 dp of height shows a whole section without scrolling.
        assertFalse(PanelLayout.twoColumns(1280, 800))
    }

    @Test
    fun narrowLandscapeKeepsOneColumn() {
        // A short but narrow window would give each column ~300 dp.
        assertFalse(PanelLayout.twoColumns(600, 320))
    }

    @Test
    fun wideSplitScreenWindowSplits() {
        assertTrue(PanelLayout.twoColumns(1000, 500))
    }
}
