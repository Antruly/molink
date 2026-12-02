package com.molink.app

import android.graphics.RectF
import android.graphics.SurfaceTexture
import android.os.Bundle
import android.view.Surface
import android.view.TextureView
import android.view.WindowManager
import androidx.activity.ComponentActivity
import androidx.activity.compose.setContent
import androidx.activity.enableEdgeToEdge
import androidx.compose.foundation.Canvas
import androidx.compose.foundation.background
import androidx.compose.foundation.border
import androidx.compose.foundation.clickable
import androidx.compose.foundation.shape.RoundedCornerShape
import androidx.compose.foundation.gestures.awaitEachGesture
import androidx.compose.foundation.gestures.awaitFirstDown
import androidx.compose.foundation.layout.Arrangement
import androidx.compose.foundation.layout.Box
import androidx.compose.foundation.layout.BoxWithConstraints
import androidx.compose.foundation.layout.Column
import androidx.compose.foundation.layout.Row
import androidx.compose.foundation.layout.Spacer
import androidx.compose.foundation.layout.WindowInsets
import androidx.compose.foundation.layout.fillMaxSize
import androidx.compose.foundation.layout.fillMaxWidth
import androidx.compose.foundation.layout.height
import androidx.compose.foundation.layout.ime
import androidx.compose.foundation.layout.imePadding
import androidx.compose.foundation.layout.navigationBarsPadding
import androidx.compose.foundation.layout.offset
import androidx.compose.foundation.layout.padding
import androidx.compose.foundation.layout.size
import androidx.compose.foundation.layout.statusBarsPadding
import androidx.compose.foundation.layout.width
import androidx.compose.foundation.lazy.LazyColumn
import androidx.compose.foundation.lazy.items
import androidx.compose.foundation.text.BasicTextField
import androidx.compose.foundation.text.KeyboardActions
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
import androidx.compose.runtime.LaunchedEffect
import androidx.compose.runtime.collectAsState
import androidx.compose.runtime.getValue
import androidx.compose.runtime.mutableStateListOf
import androidx.compose.runtime.mutableStateOf
import androidx.compose.runtime.remember
import androidx.compose.runtime.setValue
import androidx.compose.runtime.rememberUpdatedState
import androidx.compose.ui.viewinterop.AndroidView
import com.molink.app.net.ConnectionState
import com.molink.app.net.FrameStats
import com.molink.app.net.Molk
import com.molink.app.net.MolinkConnection
import androidx.compose.ui.Alignment
import androidx.compose.ui.Modifier
import androidx.compose.ui.geometry.Rect
import androidx.compose.ui.geometry.Offset
import androidx.compose.ui.graphics.Color
import androidx.compose.ui.graphics.drawscope.drawIntoCanvas
import androidx.compose.ui.graphics.nativeCanvas
import androidx.compose.ui.input.key.Key
import androidx.compose.ui.input.key.KeyEvent
import androidx.compose.ui.input.key.KeyEventType
import androidx.compose.ui.input.key.key
import androidx.compose.ui.input.key.onPreviewKeyEvent
import androidx.compose.ui.input.key.type
import androidx.compose.ui.input.pointer.pointerInput
import androidx.compose.ui.platform.LocalDensity
import androidx.compose.ui.platform.LocalFocusManager
import androidx.compose.ui.platform.LocalSoftwareKeyboardController
import androidx.compose.ui.focus.FocusRequester
import androidx.compose.ui.focus.focusRequester
import androidx.compose.ui.text.TextRange
import androidx.compose.ui.text.TextStyle
import androidx.compose.ui.text.input.ImeAction
import androidx.compose.ui.text.input.TextFieldValue
import androidx.compose.ui.text.style.TextAlign
import androidx.compose.ui.unit.dp
import androidx.compose.ui.unit.sp
import kotlinx.coroutines.delay
import kotlin.math.min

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
        // Edge-to-edge: the picture is centred on the display (symmetric bars
        // on any notch/gesture-bar layout) and a touch maps 1:1 to the screen.
        // The toolbar and the handle pad themselves into the insets.
        enableEdgeToEdge()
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
            .statusBarsPadding()
            .navigationBarsPadding()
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

/// The picture occupies the largest centred rectangle with the host's aspect
/// ratio; the bars around it are letterboxing, not part of the remote screen.
/// The same rectangle maps touches, so a tap lands where it looks.
private fun pictureRect(viewW: Float, viewH: Float, imageW: Int, imageH: Int): RectF? {
    if (imageW <= 0 || imageH <= 0 || viewW <= 0f || viewH <= 0f) return null
    val scale = min(viewW / imageW, viewH / imageH)
    val w = imageW * scale
    val h = imageH * scale
    val left = (viewW - w) / 2f
    val top = (viewH - h) / 2f
    return RectF(left, top, left + w, top + h)
}

/// The hidden IME field always holds one space so backspace has something to
/// delete. It is never sent: the diff against `imeStable` treats it as the
/// unchanged prefix.
private const val IME_SENTINEL = " "

/// Upper bound on backspaces sent for one field change. A selection delete can
/// remove hundreds of characters; a runaway batch would flood the input queue,
/// and the host's document is not worse off for stopping short.
private const val MAX_IME_BACKSPACES = 64

/// Browser `KeyboardEvent.code` for a key a keyboard sends as a special key
/// rather than as text. Letters and punctuation are left to the IME (they
/// reach the host as a `text` event); these would otherwise be swallowed by
/// the field or move its cursor.
private fun keyboardCode(event: KeyEvent): String? = when (event.key) {
    Key.Backspace -> "Backspace"
    Key.Enter, Key.NumPadEnter -> "Enter"
    Key.Tab -> "Tab"
    Key.Escape -> "Escape"
    Key.Delete -> "Delete"
    Key.DirectionLeft -> "ArrowLeft"
    Key.DirectionRight -> "ArrowRight"
    Key.DirectionUp -> "ArrowUp"
    Key.DirectionDown -> "ArrowDown"
    Key.MoveHome -> "Home"
    Key.MoveEnd -> "End"
    Key.PageUp -> "PageUp"
    Key.PageDown -> "PageDown"
    else -> null
}

/// Picture coordinates in [0, 1] for one touch position. While a button is
/// held the point is clamped to the edge (a drag leaving the picture must keep
/// feeding the host); free moves outside it are dropped by the caller.
private fun normalized(position: Offset, rect: RectF): Pair<Double, Double> {
    val nx = ((position.x - rect.left) / rect.width()).coerceIn(0f, 1f)
    val ny = ((position.y - rect.top) / rect.height()).coerceIn(0f, 1f)
    return nx.toDouble() to ny.toDouble()
}

@Composable
private fun SessionScreen(host: Host, onDisconnect: () -> Unit) {
    var toolbarVisible by remember { mutableStateOf(true) }
    // The connection lives with the screen: leaving it closes the socket.
    val connection = remember(host.address, host.code) {
        MolinkConnection(address = host.address, code = host.code)
    }
    val connectionState by connection.state.collectAsState()
    val stats by connection.stats.collectAsState()
    // The picture size: the decoder's output once a stream decodes, otherwise
    // the welcome's screen size, so the SurfaceView exists before the first
    // frame and a tap maps to the right rectangle from the start.
    val sessionScreen = (connectionState as? ConnectionState.Connected)?.session
    val pictureWidth = stats.width.takeIf { it > 0 } ?: sessionScreen?.screenWidth ?: 0
    val pictureHeight = stats.height.takeIf { it > 0 } ?: sessionScreen?.screenHeight ?: 0
    DisposableEffect(connection) {
        connection.connect()
        onDispose { connection.close() }
    }
    // Showing the toolbar for a moment and leaving it up would cover the
    // remote title bars; it retracts after a short pause and the handle below
    // brings it back with one tap.
    LaunchedEffect(toolbarVisible) {
        if (toolbarVisible) {
            delay(4000)
            toolbarVisible = false
        }
    }
    val status = when (val s = connectionState) {
        is ConnectionState.Connecting -> s.message
        is ConnectionState.Failed -> s.message
        is ConnectionState.Connected ->
            "已连接 · ${s.session.screenWidth}×${s.session.screenHeight}"
        ConnectionState.Idle -> "未连接"
    }
    val liveStatus = if (stats.hasPicture) {
        val codec = if (stats.codec.isNotEmpty()) " · ${stats.codec}" else ""
        "${stats.width}×${stats.height}$codec · ${stats.fps} fps · ${stats.kbps} KB/s"
    } else {
        status
    }
    // The IME is opened only by the toolbar button or the keyboard handle; a
    // tap on the picture is a mouse event and never raises it. The host has no
    // "editable field took focus" message yet, so the toolbar is the entry
    // point until that protocol event exists.
    val keyboard = LocalSoftwareKeyboardController.current
    val keyboardFocus = remember { FocusRequester() }
    val focusManager = LocalFocusManager.current
    val imeVisible = WindowInsets.ime.getBottom(LocalDensity.current) > 0
    // Bumped by the toolbar button; a LaunchedEffect then focuses and shows,
    // which is the order Android requires (show() before focus is ignored).
    var imeRequest by remember { mutableStateOf(0) }
    // The hidden field always carries one sentinel space so the IME has
    // something to delete: backspace on an empty field produces no change
    // event, and the host would never hear the key. `imeStable` mirrors the
    // field's committed content -- the IME edits relative to what it believes
    // the field holds, so the field is never cleared behind its back (doing so
    // made Gboard replay characters it thought were still there).
    var imeValue by remember {
        mutableStateOf(TextFieldValue(IME_SENTINEL, TextRange(IME_SENTINEL.length)))
    }
    var imeStable by remember { mutableStateOf(IME_SENTINEL) }
    var gestureHint by remember { mutableStateOf("") }
    // The pointer handler must not be restarted when the IME opens (that would
    // cancel a drag in progress); it reads the current value instead.
    val imeVisibleNow by rememberUpdatedState(imeVisible)

    LaunchedEffect(imeRequest) {
        if (imeRequest > 0 && !imeVisible) {
            keyboardFocus.requestFocus()
            delay(60)
            keyboard?.show()
        }
    }

    // `imePadding` keeps the picture out from under the keyboard: the layout
    // shrinks to the visible area and the aspect-fit rectangle recentres
    // there, instead of the keyboard covering the bottom of the remote screen.
    Box(modifier = Modifier.fillMaxSize().background(Color.Black).imePadding()) {
        // The video path: MediaCodec paints into this surface, which the
        // window compositor scales into the aspect-fit rectangle. It sits
        // under the Compose canvas, so it is invisible on the tile path.
        if (pictureWidth > 0 && pictureHeight > 0) {
            BoxWithConstraints(modifier = Modifier.fillMaxSize()) {
                val rect = pictureRect(
                    maxWidth.value,
                    maxHeight.value,
                    pictureWidth,
                    pictureHeight,
                )
                if (rect != null && rect.width() > 0f && rect.height() > 0f) {
                    RemoteVideoSurface(
                        connection = connection,
                        width = pictureWidth,
                        height = pictureHeight,
                        modifier = Modifier
                            .offset(x = rect.left.dp, y = rect.top.dp)
                            .size(width = rect.width().dp, height = rect.height().dp),
                    )
                }
            }
        }
        // The tile path: a persistent bitmap blitted into the same rectangle,
        // so the two paths letterbox identically. Hidden as soon as the host
        // moves the session to a stream, or the stale tile picture would draw
        // over the video.
        val streamActive = stats.streamPainted > 0
        if (!streamActive) {
            Canvas(modifier = Modifier.fillMaxSize()) {
                connection.renderer.version
                val rectF = pictureRect(size.width, size.height, pictureWidth, pictureHeight)
                    ?: return@Canvas
                drawIntoCanvas { canvas ->
                    connection.renderer.draw(canvas.nativeCanvas, rectF)
                }
            }
        }
        // Direct pointer: a touch is a mouse press at the point under the
        // finger, moves follow, and lifting releases. No tap detector sits on
        // top of it -- a tap must be a click on the host, not a UI toggle.
        Box(
            modifier = Modifier
                .fillMaxSize()
                .pointerInput(connection, pictureWidth, pictureHeight) {
                    awaitEachGesture {
                        val down = awaitFirstDown(requireUnconsumed = false)
                        val rect = pictureRect(
                            size.width.toFloat(),
                            size.height.toFloat(),
                            pictureWidth,
                            pictureHeight,
                        ) ?: return@awaitEachGesture
                        if (!rect.contains(down.position.x, down.position.y)) return@awaitEachGesture
                        down.consume()
                        // A tap on the picture is a click on the remote screen;
                        // it also dismisses a keyboard that is covering it.
                        if (imeVisibleNow) {
                            keyboard?.hide()
                            focusManager.clearFocus(force = true)
                        }
                        val start = normalized(down.position, rect)
                        android.util.Log.i(
                            "MolinkInput",
                            "down ${down.position.x.toInt()},${down.position.y.toInt()} " +
                                "-> ${start.first},${start.second}",
                        )
                        connection.sendPress(start.first, start.second, Molk.BUTTON_LEFT)
                        var last = down.position
                        while (true) {
                            val event = awaitPointerEvent()
                            if (event.changes.count { it.pressed } > 1) {
                                // A second finger starts a scroll gesture; the
                                // press is released so the host never keeps a
                                // button down while the picture scrolls.
                                gestureHint = "双指手势将在下一步接入"
                                break
                            }
                            val change = event.changes.firstOrNull { it.id == down.id } ?: break
                            if (!change.pressed) break
                            if ((change.position - last).getDistance() > 1f) {
                                // Clamped to the picture edge: a drag that
                                // leaves the view must keep feeding the host.
                                val point = normalized(change.position, rect)
                                connection.sendMove(point.first, point.second)
                                last = change.position
                                change.consume()
                            }
                        }
                        connection.sendRelease(Molk.BUTTON_LEFT)
                    }
                },
        )

        // Placeholder until the first frame paints: connection progress and
        // errors stay readable, and the reconnect action is here.
        if (!stats.hasPicture) {
            Column(
                horizontalAlignment = Alignment.CenterHorizontally,
                modifier = Modifier
                    .align(Alignment.Center)
                    .padding(horizontal = 24.dp),
            ) {
                Text(
                    status,
                    color = if (connectionState is ConnectionState.Failed) Color(0xFFFF8F87) else Color(0xFFA8B5C7),
                    fontSize = 14.sp,
                    textAlign = TextAlign.Center,
                )
                if (connectionState is ConnectionState.Failed) {
                    TextButton(onClick = { connection.connect() }) { Text("重新连接") }
                } else if (connectionState is ConnectionState.Connected) {
                    Text(
                        when {
                            stats.decodeError != null -> "硬件解码启动失败：${stats.decodeError}"
                            stats.empty > 60 -> "主机暂时没有可显示的帧，正在请求关键帧…"
                            else -> "等待主机画面…"
                        },
                        color = Color(0xFF6B7A90),
                        fontSize = 12.sp,
                        textAlign = TextAlign.Center,
                    )
                }
            }
        }

        // A picture that stopped updating is not a dead session: the host is
        // encoding a video stream this build cannot decode. Keep the last
        // frame visible and say why it froze.
        if (stats.hasPicture && stats.codec.isEmpty() && stats.idlePaintSeconds >= 3) {
            Text(
                "画面已暂停：主机暂时没有新的帧。",
                color = Color(0xFFEEF3FA),
                fontSize = 11.sp,
                modifier = Modifier
                    .align(Alignment.BottomCenter)
                    .navigationBarsPadding()
                    .padding(bottom = 44.dp)
                    .background(Color(0xE61E2938), RoundedCornerShape(8.dp))
                    .padding(horizontal = 12.dp, vertical = 6.dp),
            )
        }

        // Hidden field that owns the IME. Committed characters go to the host
        // as `text` while pinyin composition stays local; the sentinel space
        // keeps backspace observable on an otherwise empty field. The diff
        // against `imeStable` is what the user actually changed (append,
        // backspace, or a selection replacement).
        BasicTextField(
            value = imeValue,
            onValueChange = { value ->
                if (value.composition != null) {
                    // Pinyin in progress: client-side only, the host must not
                    // see it until a candidate is committed.
                    imeValue = value
                } else {
                    val text = value.text
                    var prefix = 0
                    val shared = minOf(imeStable.length, text.length)
                    while (prefix < shared && imeStable[prefix] == text[prefix]) prefix++
                    val removed = imeStable.length - prefix
                    val appended = text.substring(prefix)
                    repeat(minOf(removed, MAX_IME_BACKSPACES)) {
                        connection.sendKey("Backspace", true)
                        connection.sendKey("Backspace", false)
                    }
                    if (appended.isNotEmpty()) {
                        val run = StringBuilder()
                        for (c in appended) {
                            if (c == '\n') {
                                if (run.isNotEmpty()) {
                                    connection.sendText(run.toString())
                                    run.setLength(0)
                                }
                                connection.sendKey("Enter", true)
                                connection.sendKey("Enter", false)
                            } else {
                                run.append(c)
                            }
                        }
                        if (run.isNotEmpty()) connection.sendText(run.toString())
                    }
                    // Deleting the sentinel empties the field; put it back so
                    // the next backspace produces another change event.
                    if (text.isEmpty()) {
                        imeStable = IME_SENTINEL
                        imeValue = TextFieldValue(IME_SENTINEL, TextRange(IME_SENTINEL.length))
                    } else {
                        imeStable = text
                        imeValue = value
                    }
                }
            },
            modifier = Modifier
                .size(1.dp)
                .focusRequester(keyboardFocus)
                .onPreviewKeyEvent { event ->
                    val code = keyboardCode(event) ?: return@onPreviewKeyEvent false
                    when (event.type) {
                        // Send the press whole. A hardware Backspace here
                        // arrives as KeyDown only -- the matching KeyUp is
                        // eaten before this handler -- so waiting for it would
                        // leave the host holding the key. Auto-repeat produces
                        // more KeyDowns, which become more presses.
                        KeyEventType.KeyDown -> {
                            connection.sendKey(code, true)
                            connection.sendKey(code, false)
                            true
                        }
                        KeyEventType.KeyUp -> true
                        else -> false
                    }
                },
            textStyle = TextStyle(color = Color.Transparent),
            keyboardOptions = KeyboardOptions(imeAction = ImeAction.None),
            keyboardActions = KeyboardActions(),
        )
        if (toolbarVisible) {
            Row(
                modifier = Modifier
                    .align(Alignment.TopCenter)
                    .fillMaxWidth()
                    .background(Color(0xF21E2938))
                    .statusBarsPadding()
                    .padding(horizontal = 8.dp, vertical = 6.dp),
                verticalAlignment = Alignment.CenterVertically,
            ) {
                Column(Modifier.weight(1f)) {
                    Text(host.label, color = Color.White, fontSize = 14.sp)
                    Text(
                        liveStatus,
                        color = if (connectionState is ConnectionState.Failed) {
                            Color(0xFFFF8F87)
                        } else {
                            Color(0xFFA8B5C7)
                        },
                        fontSize = 11.sp,
                    )
                }
                IconButton(onClick = {
                    if (imeVisibleNow) {
                        keyboard?.hide()
                        focusManager.clearFocus(force = true)
                        gestureHint = ""
                    } else {
                        imeRequest += 1
                    }
                }) {
                    Icon(
                        Icons.Filled.Keyboard,
                        contentDescription = if (imeVisibleNow) "收起键盘" else "键盘",
                        tint = if (imeVisibleNow) Color(0xFF5EEAD4) else Color.White,
                    )
                }
                IconButton(onClick = onDisconnect) {
                    Icon(Icons.Filled.Close, contentDescription = "断开", tint = Color.White)
                }
            }
        } else {
            // Always-visible handle: one tap brings the toolbar back without
            // stealing a tap that belongs to the remote picture. The pill is
            // small on purpose; the touch target around it is not.
            Box(
                modifier = Modifier
                    .align(Alignment.BottomCenter)
                    .navigationBarsPadding()
                    .padding(bottom = 6.dp)
                    .size(width = 120.dp, height = 26.dp)
                    .clickable { toolbarVisible = true },
                contentAlignment = Alignment.Center,
            ) {
                Box(
                    modifier = Modifier
                        .width(44.dp)
                        .height(4.dp)
                        .background(Color(0x80EEF3FA), RoundedCornerShape(2.dp)),
                )
            }
        }
        if (gestureHint.isNotEmpty()) {
            Text(
                gestureHint,
                color = Color(0xFFA8B5C7),
                fontSize = 11.sp,
                modifier = Modifier
                    .align(Alignment.BottomCenter)
                    .padding(bottom = 20.dp),
            )
        }
    }
}

/// The surface MediaCodec renders into. A `TextureView` rather than a
/// `SurfaceView`: the texture is composited inside the window, so it keeps the
/// window's z-order with the toolbar and the pointer layer, appears in
/// screenshots, and needs no punch-through/transparent-region dance inside a
/// Compose hierarchy. The cost is one GPU blit per frame, which a phone GPU
/// does without noticing next to decoding.
@Composable
private fun RemoteVideoSurface(
    connection: MolinkConnection,
    width: Int,
    height: Int,
    modifier: Modifier,
) {
    val currentWidth by rememberUpdatedState(width)
    val currentHeight by rememberUpdatedState(height)
    // [w, h] of the texture the decoder currently renders into; zero while
    // nothing is attached, so a recreated texture always re-attaches.
    val attached = remember { intArrayOf(0, 0) }
    val surfaceHolder = remember { arrayOfNulls<Surface>(1) }

    fun attachIfReady(surfaceTexture: SurfaceTexture) {
        val w = currentWidth
        val h = currentHeight
        if (w <= 0 || h <= 0) return
        if (attached[0] == w && attached[1] == h) return
        surfaceTexture.setDefaultBufferSize(w, h)
        val surface = surfaceHolder[0] ?: Surface(surfaceTexture).also { surfaceHolder[0] = it }
        connection.attachVideoSurface(surface, w, h)
        attached[0] = w
        attached[1] = h
    }

    AndroidView(
        modifier = modifier,
        factory = { context ->
            TextureView(context).apply {
                surfaceTextureListener = object : TextureView.SurfaceTextureListener {
                    override fun onSurfaceTextureAvailable(texture: SurfaceTexture, w: Int, h: Int) {
                        attached[0] = 0
                        attached[1] = 0
                        attachIfReady(texture)
                    }

                    override fun onSurfaceTextureSizeChanged(texture: SurfaceTexture, w: Int, h: Int) {
                        attachIfReady(texture)
                    }

                    override fun onSurfaceTextureDestroyed(texture: SurfaceTexture): Boolean {
                        attached[0] = 0
                        attached[1] = 0
                        connection.detachVideoSurface()
                        surfaceHolder[0]?.release()
                        surfaceHolder[0] = null
                        return true
                    }

                    override fun onSurfaceTextureUpdated(texture: SurfaceTexture) = Unit
                }
            }
        },
        update = { view ->
            // The host resolution can change (rotation, display switch); a
            // different frame size needs the texture (and decoder) rebuilt.
            view.surfaceTexture?.let { attachIfReady(it) }
        },
    )
}
