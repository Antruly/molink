package com.molink.app.ui

import androidx.compose.material.icons.Icons
import androidx.compose.material.icons.filled.Visibility
import androidx.compose.material.icons.filled.VisibilityOff
import androidx.compose.material3.Icon
import androidx.compose.material3.IconButton
import androidx.compose.runtime.Composable
import androidx.compose.ui.Modifier
import androidx.compose.ui.graphics.Color

/// The session toolbar's 「只看不控」 switch.
///
/// It is not the host's policy: the host still grants input, this phone just
/// stops sending it. So the badge on the toolbar and this button's
/// description say 「只看不控」, while the host's own 「仅查看」 stays a separate
/// chip. The strip's latched modifiers and the IME are released by the caller
/// before [onClick] -- the button only reports the tap, which is what the
/// device test checks.
@Composable
internal fun ViewOnlyButton(
    viewOnly: Boolean,
    onClick: () -> Unit,
    modifier: Modifier = Modifier,
) {
    IconButton(onClick = onClick, modifier = modifier) {
        Icon(
            if (viewOnly) Icons.Filled.Visibility else Icons.Filled.VisibilityOff,
            contentDescription = if (viewOnly) {
                "只看不控已开启，点按恢复控制"
            } else {
                "只看不控：停止发送鼠标与键盘"
            },
            tint = if (viewOnly) Color(0xFFFFC66D) else Color.White,
        )
    }
}
