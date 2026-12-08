package com.molink.app.ui

import androidx.compose.ui.test.junit4.createComposeRule
import androidx.compose.ui.test.onNodeWithContentDescription
import androidx.compose.ui.test.performClick
import androidx.test.ext.junit.runners.AndroidJUnit4
import org.junit.Assert.assertEquals
import org.junit.Rule
import org.junit.Test
import org.junit.runner.RunWith

/// One device check for the session toolbar's new control: the 「只看不控」
/// button carries its own accessibility description (it is an icon only) and a
/// tap reaches the callback. The switch's effect on the socket is covered by
/// the connection's input gate, not here.
@RunWith(AndroidJUnit4::class)
class ViewOnlyButtonTest {

    @get:Rule
    val compose = createComposeRule()

    @Test
    fun tapReportsTheTap() {
        var taps = 0
        compose.setContent {
            ViewOnlyButton(viewOnly = false, onClick = { taps += 1 })
        }
        compose.onNodeWithContentDescription("只看不控：停止发送鼠标与键盘").performClick()
        compose.runOnIdle { assertEquals(1, taps) }
    }
}
