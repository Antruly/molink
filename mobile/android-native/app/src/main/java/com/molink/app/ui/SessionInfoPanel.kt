package com.molink.app.ui

import android.content.ClipData
import android.content.ClipboardManager
import android.os.SystemClock
import android.util.Log
import androidx.compose.foundation.background
import androidx.compose.foundation.border
import androidx.compose.foundation.layout.Column
import androidx.compose.foundation.layout.Row
import androidx.compose.foundation.layout.Spacer
import androidx.compose.foundation.layout.displayCutoutPadding
import androidx.compose.foundation.layout.fillMaxSize
import androidx.compose.foundation.layout.fillMaxWidth
import androidx.compose.foundation.layout.height
import androidx.compose.foundation.layout.navigationBarsPadding
import androidx.compose.foundation.layout.padding
import androidx.compose.foundation.layout.statusBarsPadding
import androidx.compose.foundation.layout.width
import androidx.compose.foundation.rememberScrollState
import androidx.compose.foundation.shape.RoundedCornerShape
import androidx.compose.foundation.text.selection.SelectionContainer
import androidx.compose.foundation.verticalScroll
import androidx.compose.material.icons.Icons
import androidx.compose.material.icons.filled.Close
import androidx.compose.material3.Button
import androidx.compose.material3.Icon
import androidx.compose.material3.IconButton
import androidx.compose.material3.Surface
import androidx.compose.material3.Text
import androidx.compose.runtime.Composable
import androidx.compose.runtime.LaunchedEffect
import androidx.compose.runtime.getValue
import androidx.compose.runtime.mutableLongStateOf
import androidx.compose.runtime.mutableStateOf
import androidx.compose.runtime.remember
import androidx.compose.runtime.setValue
import androidx.compose.ui.Alignment
import androidx.compose.ui.Modifier
import androidx.compose.ui.graphics.Color
import androidx.compose.ui.platform.LocalContext
import androidx.compose.ui.text.font.FontFamily
import androidx.compose.ui.text.style.TextOverflow
import androidx.compose.ui.unit.dp
import androidx.compose.ui.unit.sp
import kotlinx.coroutines.delay

private val Ink = Color(0xFFEEF3FA)
private val Muted = Color(0xFFA8B5C7)
private val Faint = Color(0xFF6B7A90)
private val Panel = Color(0xFF151D2B)
private val Line = Color(0xFF3A4C62)

/// The session detail page: what this device is connected to, how the picture
/// is being decoded, and what the link looks like -- plus one tap to copy the
/// same facts as a short diagnostics block for a bug report.
///
/// It is a full page for the same reason the other panels are not sheets: this
/// Compose tree swallowed list drags under a scrim.
@Composable
internal fun SessionInfoPanel(
    facts: SessionFacts,
    /// `SystemClock.elapsedRealtime()` when the current socket said `welcome`,
    /// or null while there is no live session. The page ticks the length
    /// locally instead of freezing the value it opened with.
    connectedAt: Long?,
    onClose: () -> Unit,
) {
    var nowMs by remember { mutableLongStateOf(SystemClock.elapsedRealtime()) }
    LaunchedEffect(connectedAt) {
        while (connectedAt != null) {
            delay(1000)
            nowMs = SystemClock.elapsedRealtime()
        }
    }
    val live = if (connectedAt != null) {
        facts.copy(uptimeSeconds = ((nowMs - connectedAt) / 1000).coerceAtLeast(0))
    } else {
        facts
    }
    val text = SessionInfo.diagnostics(live)

    var copied by remember { mutableStateOf(false) }
    LaunchedEffect(copied) {
        if (copied) {
            delay(2500)
            copied = false
        }
    }
    val clipboard = LocalContext.current.getSystemService(ClipboardManager::class.java)

    Surface(color = Panel, modifier = Modifier.fillMaxSize()) {
        Column(
            modifier = Modifier
                .fillMaxSize()
                .statusBarsPadding()
                .navigationBarsPadding()
                .displayCutoutPadding()
                .padding(horizontal = 14.dp, vertical = 8.dp),
        ) {
            Row(
                modifier = Modifier.fillMaxWidth(),
                verticalAlignment = Alignment.CenterVertically,
            ) {
                Text("会话详情", color = Ink, fontSize = 16.sp, modifier = Modifier.weight(1f))
                IconButton(onClick = onClose) {
                    Icon(Icons.Filled.Close, contentDescription = "关闭", tint = Muted)
                }
            }
            Text(
                "这台设备与主机的当前状态；复制后可直接粘贴到反馈里。",
                color = Faint,
                fontSize = 11.sp,
                modifier = Modifier.padding(bottom = 8.dp),
            )
            Spacer(Modifier.fillMaxWidth().height(1.dp).background(Line))

            Column(
                modifier = Modifier
                    .weight(1f)
                    .padding(top = 10.dp)
                    .verticalScroll(rememberScrollState()),
            ) {
                SessionInfo.sections(live).forEach { section ->
                    Text(
                        section.title,
                        color = Muted,
                        fontSize = 12.sp,
                        modifier = Modifier.padding(bottom = 4.dp),
                    )
                    Column(
                        modifier = Modifier
                            .fillMaxWidth()
                            .padding(bottom = 10.dp)
                            .border(1.dp, Line, RoundedCornerShape(12.dp))
                            .padding(horizontal = 12.dp, vertical = 4.dp),
                    ) {
                        section.rows.forEach { row ->
                            Row(
                                modifier = Modifier.fillMaxWidth().padding(vertical = 5.dp),
                                verticalAlignment = Alignment.Top,
                            ) {
                                Text(
                                    row.label,
                                    color = Muted,
                                    fontSize = 12.sp,
                                    maxLines = 1,
                                    modifier = Modifier.width(78.dp),
                                )
                                Text(
                                    row.value,
                                    color = Ink,
                                    fontSize = 13.sp,
                                    modifier = Modifier.weight(1f),
                                    overflow = TextOverflow.Visible,
                                )
                            }
                        }
                    }
                }

                Text("诊断信息", color = Muted, fontSize = 12.sp)
                Text(
                    "上面的参数整理成一段文本；不含验证码，也不含剪贴板内容。",
                    color = Faint,
                    fontSize = 11.sp,
                    modifier = Modifier.padding(top = 2.dp, bottom = 6.dp),
                )
                Column(
                    modifier = Modifier
                        .fillMaxWidth()
                        .border(1.dp, Line, RoundedCornerShape(12.dp))
                        .padding(horizontal = 12.dp, vertical = 10.dp),
                ) {
                    SelectionContainer {
                        Text(
                            text,
                            color = Muted,
                            fontSize = 10.sp,
                            lineHeight = 15.sp,
                            fontFamily = FontFamily.Monospace,
                        )
                    }
                }
                Spacer(Modifier.height(10.dp))
            }

            // The list scrolls under this boundary; a rule makes the cut read
            // as "more below" rather than as a row hidden by the button.
            Spacer(Modifier.fillMaxWidth().height(1.dp).background(Line))
            Spacer(Modifier.height(8.dp))
            Button(
                onClick = {
                    clipboard?.setPrimaryClip(
                        ClipData.newPlainText("moLink 会话详情", text),
                    )
                    copied = true
                    Log.i("MolinkSession", "info copied (${text.length} chars)")
                },
                modifier = Modifier.fillMaxWidth().height(44.dp),
                shape = RoundedCornerShape(50),
            ) {
                Text(if (copied) "已复制到手机剪贴板" else "复制诊断信息", color = Color(0xFF052E28))
            }
            Text(
                "复制的内容会替换手机当前剪贴板。",
                color = Faint,
                fontSize = 11.sp,
                modifier = Modifier.padding(top = 6.dp),
            )
        }
    }
}
