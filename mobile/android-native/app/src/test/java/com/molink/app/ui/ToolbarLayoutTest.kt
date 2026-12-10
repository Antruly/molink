package com.molink.app.ui

import org.junit.Assert.assertFalse
import org.junit.Assert.assertTrue
import org.junit.Test

class ToolbarLayoutTest {

    // A 1080x2340 phone at 440 dpi is 393 x 851 dp, the same phone sideways is
    // 851 x 393 dp.

    @Test
    fun portraitPhoneAtDefaultFontKeepsOneRow() {
        assertFalse(ToolbarLayout.twoRows(393f, 1.0f))
    }

    @Test
    fun portraitPhoneAtLargeFontSplits() {
        assertTrue(ToolbarLayout.twoRows(393f, 1.3f))
    }

    @Test
    fun landscapePhoneAtLargeFontKeepsOneRow() {
        // 851 dp leaves the label ~550 dp, which the 1.3x font still fills.
        assertFalse(ToolbarLayout.twoRows(851f, 1.3f))
    }

    @Test
    fun tabletKeepsOneRow() {
        assertFalse(ToolbarLayout.twoRows(1280f, 1.3f))
    }

    @Test
    fun justBelowTheThresholdSplits() {
        assertTrue(ToolbarLayout.twoRows(479f, 1.2f))
        assertFalse(ToolbarLayout.twoRows(480f, 1.2f))
    }

    @Test
    fun portOnlyStacksInTheTwoRowShape() {
        assertTrue(ToolbarLayout.stackLabelPort(twoRows = true, hasPort = true))
        assertFalse(ToolbarLayout.stackLabelPort(twoRows = true, hasPort = false))
        assertFalse(ToolbarLayout.stackLabelPort(twoRows = false, hasPort = true))
    }
}
