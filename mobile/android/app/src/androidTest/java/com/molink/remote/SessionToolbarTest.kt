package com.molink.remote

import android.widget.Button
import androidx.test.core.app.ApplicationProvider
import androidx.test.ext.junit.runners.AndroidJUnit4
import androidx.test.platform.app.InstrumentationRegistry
import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertNotNull
import org.junit.Assert.assertTrue
import org.junit.Test
import org.junit.runner.RunWith

/**
 * The smallest useful instrumentation test for the in-session toolbar: the
 * view-only button exists, carries an accessibility description, and pressing
 * it calls back with the new state exactly once per press.
 *
 * The toolbar is built on the main thread directly (no activity) because it
 * is a plain view; that keeps the test independent of the WebView loading a
 * host page.
 */
@RunWith(AndroidJUnit4::class)
class SessionToolbarTest {

    @Test
    fun viewOnlyButton_notifiesCallback() {
        val context = ApplicationProvider.getApplicationContext<android.content.Context>()
        val toolbar = SessionToolbar(context)

        val states = mutableListOf<Boolean>()
        toolbar.onViewOnlyChanged = { states.add(it) }

        val button = toolbar.findViewWithTag<Button>(SessionToolbar.TAG_VIEW_ONLY)
        assertNotNull("view-only button is tagged", button)
        assertNotNull("view-only button has a contentDescription", button.contentDescription)

        fun press() = InstrumentationRegistry.getInstrumentation()
            .runOnMainSync { button.performClick() }

        press()

        assertEquals(listOf(true), states)
        assertTrue(toolbar.isViewOnly())

        press()
        assertEquals(listOf(true, false), states)
        assertFalse(toolbar.isViewOnly())
    }
}
