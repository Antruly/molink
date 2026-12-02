package com.molink.app

import android.os.Bundle
import android.view.WindowManager
import androidx.activity.ComponentActivity
import androidx.activity.compose.setContent
import androidx.compose.foundation.background
import androidx.compose.foundation.border
import androidx.compose.foundation.shape.RoundedCornerShape
import androidx.compose.foundation.gestures.detectTapGestures
import androidx.compose.foundation.gestures.awaitEachGesture
import androidx.compose.foundation.gestures.awaitFirstDown
import androidx.compose.foundation.layout.Arrangement
import androidx.compose.foundation.layout.Box
import androidx.compose.foundation.layout.Column
import androidx.compose.foundation.layout.Row
import androidx.compose.foundation.layout.Spacer
import androidx.compose.foundation.layout.fillMaxSize
import androidx.compose.foundation.layout.fillMaxWidth
import androidx.compose.foundation.layout.height
import androidx.compose.foundation.layout.padding
import androidx.compose.foundation.layout.width
import androidx.compose.foundation.layout.size
import androidx.compose.foundation.lazy.LazyColumn
import androidx.compose.foundation.lazy.items
import androidx.compose.foundation.text.BasicTextField
import androidx.compose.foundation.text.KeyboardOptions
import androidx.compose.material.icons.Icons
import androidx.compose.material.icons.filled.Close
import androidx.compose.material.icons.filled.Keyboard
import androidx.compose.material.icons.filled.PlayArrow
import androidx.compose.material3.Button
import androidx.compose.material3.ExperimentalMaterial3Api
import androidx.compose.material3.Icon
import androidx.compose.material3.IconButton
import androidx.compose.material3.MaterialTheme
import androidx.compose.material3.OutlinedTextField
import androidx.compose.material3.Surface
import androidx.compose.material3.Text
import androidx.compose.material3.TextButton
import androidx.compose.material3.darkColorScheme
import androidx.compose.runtime.Composable
import androidx.compose.runtime.DisposableEffect
import androidx.compose.runtime.collectAsState
import androidx.compose.runtime.getValue
import androidx.compose.runtime.mutableStateListOf
import androidx.compose.runtime.mutableStateOf
import androidx.compose.runtime.remember
import androidx.compose.runtime.setValue
import com.molink.app.net.ConnectionState
import com.molink.app.net.MolinkConnection
import androidx.compose.ui.Alignment
import androidx.compose.ui.Modifier
import androidx.compose.ui.graphics.Color
import androidx.compose.ui.input.pointer.pointerInput
import androidx.compose.ui.text.input.ImeAction
import androidx.compose.ui.text.style.TextAlign
import androidx.compose.ui.unit.dp
import androidx.compose.ui.platform.LocalSoftwareKeyboardController
import androidx.compose.ui.focus.FocusRequester
import androidx.compose.ui.focus.focusRequester
import androidx.compose.ui.unit.sp

/// Mirrors the desktop web palette (`frontend/src/index.css`): blue-slate
/// canvas, raised panels with a 1px line, teal accent with dark text on it.
private val MolinkDark = darkColorScheme(
    primary = Color(0xFF5EEAD4),
    onPrimary = Color(0xFF052E28),
    primaryContainer = Color(0xFF2DD4BF),
    background = Color(0xFF151D2B),
    onBackground = Color(0xFFEEF3FA),
    surface = Color(0xFF1E2938),
    onSurface = Color(0xFFEEF3FA),
    surfaceVariant = Color(0xFF283649),
    onSurfaceVariant = Color(0xFFA8B5C7),
    outline = Color(0xFF3A4C62),
    error = Color(0xFFFF8F87),
)

private val MolinkShapes = androidx.compose.material3.Shapes(
    small = androidx.compose.foundation.shape.RoundedCornerShape(10.dp),
    medium = androidx.compose.foundation.shape.RoundedCornerShape(12.dp),
    large = androidx.compose.foundation.shape.RoundedCornerShape(16.dp),
)

class MainActivity : ComponentActivity() {
    override fun onCreate(savedInstanceState: Bundle?) {
        super.onCreate(savedInstanceState)
        // The session page owns the whole screen; the keyboard must resize it
        // rather than cover it (the toolbar stays reachable).
        window.setSoftInputMode(WindowManager.LayoutParams.SOFT_INPUT_ADJUST_RESIZE)
        setContent {
            MaterialTheme(colorScheme = MolinkDark, shapes = MolinkShapes) {
                Surface(modifier = Modifier.fillMaxSize(), color = MaterialTheme.colorScheme.background) {
                    MoLinkApp()
                }
            }
        }
    }
}

private data class Host(val address: String, val label: String, val code: String = "")

@Composable
private fun MoLinkApp() {
    var connecting by remember { mutableStateOf<Host?>(null) }
    // Recent hosts are in memory for this first milestone; persistence lands
    // with the connection manager (stage 3).
    val recents = remember { mutableStateListOf<Host>() }

    val session = connecting
    if (session == null) {
        HomeScreen(recents = recents) { host ->
            if (recents.none { it.address == host.address }) recents.add(0, host)
            connecting = host
        }
    } else {
        SessionScreen(host = session, onDisconnect = { connecting = null })
    }
}

@Composable
private fun HomeScreen(recents: List<Host>, onConnect: (Host) -> Unit) {
    var address by remember { mutableStateOf("") }
    var code by remember { mutableStateOf("") }
    var error by remember { mutableStateOf<String?>(null) }

    Column(
        modifier = Modifier
            .fillMaxSize()
            .padding(horizontal = 24.dp, vertical = 32.dp),
        verticalArrangement = Arrangement.spacedBy(16.dp),
    ) {
        Text("moLink", fontSize = 30.sp, color = MaterialTheme.colorScheme.onBackground)
        Text(
            "输入对方 ID 或地址连接",
            fontSize = 14.sp,
            color = MaterialTheme.colorScheme.onBackground.copy(alpha = 0.65f),
        )
        OutlinedTextField(
            value = address,
            onValueChange = { address = it; error = null },
            modifier = Modifier.fillMaxWidth(),
            singleLine = true,
            label = { Text("远程 ID / 地址") },
            keyboardOptions = KeyboardOptions(imeAction = ImeAction.Go),
            isError = error != null,
            supportingText = { if (error != null) Text(error!!) },
        )
        // Optional: a phone on the same network cannot read the host's
        // local-only /api/device, so the code shown on the host is what it
        // presents instead. Left blank, the client tries the local token.
        OutlinedTextField(
            value = code,
            onValueChange = { code = it },
            modifier = Modifier.fillMaxWidth(),
            singleLine = true,
            label = { Text("验证码（可留空）") },
            keyboardOptions = KeyboardOptions(imeAction = ImeAction.Done),
        )
        Button(
            onClick = {
                val value = address.trim()
                if (value.isEmpty()) {
                    error = "先输入对方 ID 或地址"
                } else {
                    onConnect(Host(value, value, code.trim()))
                }
            },
            modifier = Modifier.fillMaxWidth().height(48.dp),
            shape = RoundedCornerShape(50),
        ) {
            Icon(Icons.Filled.PlayArrow, contentDescription = null)
            Spacer(Modifier.width(8.dp))
            Text("连接")
        }

        if (recents.isEmpty()) {
            Text(
                "还没有最近连接。连过一次之后会出现在这里。",
                fontSize = 13.sp,
                color = MaterialTheme.colorScheme.onBackground.copy(alpha = 0.5f),
            )
        } else {
            Text("最近连接", fontSize = 13.sp, color = MaterialTheme.colorScheme.onBackground.copy(alpha = 0.6f))
            LazyColumn(verticalArrangement = Arrangement.spacedBy(8.dp)) {
                items(recents) { host ->
                    Surface(
                        color = MaterialTheme.colorScheme.surface,
                        shape = RoundedCornerShape(12.dp),
                        modifier = Modifier
                            .fillMaxWidth()
                            .border(1.dp, MaterialTheme.colorScheme.outline, RoundedCornerShape(12.dp)),
                    ) {
                        Row(
                            modifier = Modifier.padding(horizontal = 14.dp, vertical = 12.dp),
                            verticalAlignment = Alignment.CenterVertically,
                        ) {
                            Column(Modifier.weight(1f)) {
                                Text(host.label, color = MaterialTheme.colorScheme.onSurface)
                                Text(
                                    host.address,
                                    fontSize = 12.sp,
                                    color = MaterialTheme.colorScheme.onSurface.copy(alpha = 0.55f),
                                )
                            }
                            TextButton(onClick = { onConnect(host) }) { Text("连接") }
                        }
                    }
                }
            }
        }
    }
}

@Composable
private fun SessionScreen(host: Host, onDisconnect: () -> Unit) {
    var toolbarVisible by remember { mutableStateOf(true) }
    // Gesture feedback. The real input path replaces these lines once the
    // protocol client lands; the gesture recognition itself is final.
    var lastGesture by remember { mutableStateOf("") }
    // The connection lives with the screen: leaving it closes the socket.
    val connection = remember(host.address, host.code) {
        MolinkConnection(address = host.address, code = host.code)
    }
    val connectionState by connection.state.collectAsState()
    DisposableEffect(connection) {
        connection.connect()
        onDispose { connection.close() }
    }
    val status = when (val s = connectionState) {
        is ConnectionState.Connecting -> s.message
        is ConnectionState.Failed -> s.message
        is ConnectionState.Connected ->
            "已连接 · ${s.session.screenWidth}×${s.session.screenHeight}"
        ConnectionState.Idle -> "未连接"
    }
    // The IME is opened only by the toolbar button (or, later, by a host event
    // saying an editable field took focus). A tap on the picture is a mouse
    // event and must never raise the keyboard.
    val keyboard = LocalSoftwareKeyboardController.current
    val keyboardFocus = remember { FocusRequester() }
    var textBuffer by remember { mutableStateOf("") }

    Box(modifier = Modifier.fillMaxSize().background(Color.Black)) {
        // The picture. Until the decoder is wired this is the placeholder the
        // gestures are tested against.
        Box(
            modifier = Modifier
                .fillMaxSize()
                .pointerInput(Unit) {
                    detectTapGestures(
                        onTap = {
                            toolbarVisible = !toolbarVisible
                            lastGesture = "单击（直接指针）"
                        },
                        onLongPress = { lastGesture = "长按 = 右键" },
                    )
                }
                .pointerInput(Unit) {
                    // Two-finger drag scrolls. One finger moves the pointer.
                    awaitEachGesture {
                        val down = awaitFirstDown(requireUnconsumed = false)
                        lastGesture = "单指按下 (${down.position.x.toInt()}, ${down.position.y.toInt()})"
                        // Consume the gesture so the tap detector does not also
                        // fire while a drag is in progress.
                        while (true) {
                            val event = awaitPointerEvent()
                            val pressed = event.changes.count { it.pressed }
                            if (pressed >= 2) {
                                val delta = event.changes.first().position - event.changes.first().previousPosition
                                lastGesture = "两指滚动 Δ(${delta.x.toInt()}, ${delta.y.toInt()})"
                            }
                            if (event.changes.none { it.pressed }) break
                        }
                    }
                },
            contentAlignment = Alignment.Center,
        ) {
            val connected = connectionState as? ConnectionState.Connected
            Column(
                horizontalAlignment = Alignment.CenterHorizontally,
                modifier = Modifier.padding(horizontal = 24.dp),
            ) {
                if (connected != null) {
                    Text("已连接", color = Color(0xFF5EEAD4), fontSize = 16.sp)
                    Spacer(Modifier.height(6.dp))
                    Text(
                        "${connected.session.screenWidth}×${connected.session.screenHeight}" +
                            " · ${connected.session.tileCodec}" +
                            " · ${connected.session.videoMode}",
                        color = Color(0xFFA8B5C7),
                        fontSize = 13.sp,
                    )
                    Text(
                        "${connected.session.service} ${connected.session.version}" +
                            " · ${connected.session.captureBackend}",
                        color = Color(0xFF6B7A90),
                        fontSize = 12.sp,
                    )
                    Spacer(Modifier.height(10.dp))
                    Text("画面渲染将在下一步接入", color = Color(0xFF6B7A90), fontSize = 12.sp)
                } else {
                    Text(
                        status,
                        color = Color(0xFFA8B5C7),
                        fontSize = 14.sp,
                        textAlign = TextAlign.Center,
                    )
                    if (connectionState is ConnectionState.Failed) {
                        TextButton(onClick = { connection.connect() }) { Text("重新连接") }
                    }
                }
                Spacer(Modifier.height(8.dp))
                Text(lastGesture, color = Color(0xFF6B7A90), fontSize = 12.sp)
            }
        }

        // Hidden field that owns the IME. It is focused only on request, so a
        // tap on the remote picture never pops the keyboard.
        BasicTextField(
            value = textBuffer,
            onValueChange = { textBuffer = it },
            modifier = Modifier
                .size(1.dp)
                .focusRequester(keyboardFocus)
                .background(Color.Transparent),
        )
        if (toolbarVisible) {
            Row(
                modifier = Modifier
                    .align(Alignment.TopCenter)
                    .fillMaxWidth()
                    .background(Color(0xF21E2938))
                    .padding(horizontal = 8.dp, vertical = 6.dp),
                verticalAlignment = Alignment.CenterVertically,
            ) {
                Column(Modifier.weight(1f)) {
                    Text(host.label, color = Color.White, fontSize = 14.sp)
                    Text(
                        status,
                        color = if (connectionState is ConnectionState.Failed) {
                            Color(0xFFFF8F87)
                        } else {
                            Color(0xFFA8B5C7)
                        },
                        fontSize = 11.sp,
                    )
                }
                IconButton(onClick = {
                    keyboardFocus.requestFocus()
                    keyboard?.show()
                    lastGesture = "键盘已呼出（输入随协议接入）"
                }) {
                    Icon(Icons.Filled.Keyboard, contentDescription = "键盘", tint = Color.White)
                }
                IconButton(onClick = onDisconnect) {
                    Icon(Icons.Filled.Close, contentDescription = "断开", tint = Color.White)
                }
            }
        }
    }
}
