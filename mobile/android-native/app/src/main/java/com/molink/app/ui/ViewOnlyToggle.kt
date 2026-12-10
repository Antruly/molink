package com.molink.app.ui

import androidx.compose.foundation.layout.size
import androidx.compose.material.icons.Icons
import androidx.compose.material.icons.filled.Visibility
import androidx.compose.material.icons.filled.VisibilityOff
import androidx.compose.material3.Icon
import androidx.compose.material3.IconButton
import androidx.compose.runtime.Composable
import androidx.compose.ui.Modifier
import androidx.compose.ui.graphics.Color
import androidx.compose.ui.platform.testTag
import androidx.compose.ui.unit.dp

/// Test tag the instrumentation test clicks; a stable identity beats matching
/// the (translated) description string.
const val VIEW_ONLY_TOGGLE_TAG = "session-view-only"

/// 「只看不控」: the phone stops sending clicks and keys while the host still
/// allows them. Extracted from the session toolbar so the switch's contract --
/// one press, one callback with the new state -- can be clicked by a UI test
/// without loading a whole session.
@Composable
fun ViewOnlyToggleButton(
    viewOnly: Boolean,
    onToggle: () -> Unit,
    modifier: Modifier = Modifier,
) {
    IconButton(
        onClick = onToggle,
        modifier = modifier.size(36.dp).testTag(VIEW_ONLY_TOGGLE_TAG),
    ) {
        Icon(
            if (viewOnly) Icons.Filled.VisibilityOff else Icons.Filled.Visibility,
            contentDescription = if (viewOnly) {
                "关闭只看不控，恢复发送点击与按键"
            } else {
                "只看不控：停止发送点击与按键"
            },
            tint = if (viewOnly) Color(0xFF5EEAD4) else Color.White,
        )
    }
}
