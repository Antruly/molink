package com.molink.app.ui

import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertTrue
import org.junit.Test

class HomeLayoutTest {

    @Test fun `a phone in portrait stays one column`() {
        assertFalse(HomeLayout.twoPane(411f))
    }

    @Test fun `just under the threshold stays one column`() {
        assertFalse(HomeLayout.twoPane(719.9f))
    }

    @Test fun `the threshold itself already splits`() {
        assertTrue(HomeLayout.twoPane(720f))
    }

    @Test fun `a phone in landscape splits`() {
        // 2340x1080 at 2.625x is what the test emulator reports.
        assertTrue(HomeLayout.twoPane(891f))
    }

    @Test fun `a tablet in portrait splits`() {
        assertTrue(HomeLayout.twoPane(800f))
    }

    @Test fun `a nonsense width does not split`() {
        assertFalse(HomeLayout.twoPane(Float.NaN))
        assertFalse(HomeLayout.twoPane(0f))
    }

    @Test fun `the list gets the wider pane`() {
        assertTrue(HomeLayout.LIST_WEIGHT > HomeLayout.FORM_WEIGHT)
        assertEquals(1f, HomeLayout.FORM_WEIGHT, 0f)
    }
}
