package com.molink.app.net

import android.os.Build
import android.util.Log
import android.view.Surface
import com.molink.app.render.ScreenRenderer
import com.molink.app.render.VideoDecoder
import kotlinx.coroutines.CoroutineScope
import kotlinx.coroutines.Dispatchers
import kotlinx.coroutines.Job
import kotlinx.coroutines.SupervisorJob
import kotlinx.coroutines.channels.Channel
import kotlinx.coroutines.delay
import kotlinx.coroutines.flow.MutableStateFlow
import kotlinx.coroutines.flow.StateFlow
import kotlinx.coroutines.flow.asStateFlow
import kotlinx.coroutines.launch
import kotlinx.coroutines.withTimeoutOrNull
import okhttp3.OkHttpClient
import okhttp3.Request
import okhttp3.Response
import okhttp3.WebSocket
import okhttp3.WebSocketListener
import okio.ByteString
import org.json.JSONArray
import org.json.JSONObject
import java.util.concurrent.TimeUnit

/// What the host said in its `welcome`, reduced to what the session screen
/// shows today. Tile decoding (stage 1, second half) and the video stream
/// (stage 3) extend this instead of re-reading the raw JSON in the UI.
data class HostSession(
    val session: String,
    val protocol: Int,
    val service: String,
    val version: String,
    val screenWidth: Int,
    val screenHeight: Int,
    val tileWidth: Int,
    val tileHeight: Int,
    val tileCodec: String,
    val captureBackend: String,
    val synthetic: Boolean,
    val videoMode: String,
    val streamCodecs: List<String>,
    /// The host drives the frame clock. Set from the hello we sent, and
    /// confirmed by `welcome.video_push`; a client that gets pushes must not
    /// also poll, or every frame is encoded and sent twice.
    val pushSupported: Boolean,
)

sealed interface ConnectionState {
    data object Idle : ConnectionState
    data class Connecting(val message: String) : ConnectionState
    data class Connected(val session: HostSession) : ConnectionState
    data class Failed(val message: String) : ConnectionState
}

/// What the host shows in its session list for a phone.
private fun defaultClientName(): String {
    val model = "${Build.MANUFACTURER} ${Build.MODEL}".trim()
    return if (model.isBlank()) "moLink Android" else "moLink Android ($model)"
}

/// The host's `/api/device` payload, read only for loopback sessions.
private data class DeviceInfo(val token: String, val deviceName: String, val version: String)

/// What the session status line shows about the live picture.
data class FrameStats(
    val fps: Int = 0,
    val kbps: Int = 0,
    val painted: Long = 0,
    val empty: Long = 0,
    /// Whole seconds since the picture last changed; a host that switched to
    /// a video stream (or stopped capturing) leaves this climbing.
    val idlePaintSeconds: Int = 0,
    val width: Int = 0,
    val height: Int = 0,
    val codec: String = "",
    val decodeError: String? = null,
    /// Frames the video decoder actually painted; zero means the picture on
    /// screen is still the tile bitmap.
    val streamPainted: Long = 0,
) {
    val hasPicture: Boolean get() = painted > 0
}

/// One WebSocket session with a moLink host.
///
/// The handshake mirrors `frontend/src/lib/client.ts`: a plain
/// `GET /api/device` on a loopback host yields a session token, then
/// `ws://host:port/ws/session` carries a `hello` whose `session` field is that
/// token. A typed verification code goes in `token` instead, so a phone that
/// cannot reach `/api/device` still connects. Capabilities are deliberately
/// not advertised yet: the client has no decoder, so claiming `vp9_stream`
/// would make the host send a stream this build cannot paint.
class MolinkConnection(
    private val address: String,
    private val code: String = "",
    private val clientName: String = defaultClientName(),
) {
    private val scope = CoroutineScope(SupervisorJob() + Dispatchers.IO)
    private val client = OkHttpClient.Builder()
        .connectTimeout(8, TimeUnit.SECONDS)
        .readTimeout(0, TimeUnit.MILLISECONDS) // the session socket is idle by nature
        .build()

    private val _state = MutableStateFlow<ConnectionState>(ConnectionState.Idle)
    val state: StateFlow<ConnectionState> = _state.asStateFlow()

    /// The picture. Every received tile frame is painted into it on the
    /// socket's thread; the UI only reads it during draw.
    val renderer = ScreenRenderer()

    /// The video path: stream access units go to MediaCodec, which paints into
    /// the SurfaceView the session screen supplies.
    val video = VideoDecoder()

    private val _stats = MutableStateFlow(FrameStats())
    val stats: StateFlow<FrameStats> = _stats.asStateFlow()

    private var socket: WebSocket? = null
    private var pingJob: Job? = null
    private var welcomeJob: Job? = null
    private var pullJob: Job? = null
    private var statsJob: Job? = null
    private var closed = false
    // One token per answered frame pull; CONFLATED so a burst can never pile
    // up and make the loop send requests faster than the host answers.
    private val frameSignal = Channel<Unit>(Channel.CONFLATED)
    private var bytesSinceStats = 0L
    private var framesSinceStats = 0
    private var paintedSinceStats = 0L
    private var idlePaintSeconds = 0
    private var loggedFirstFrame = false
    private var loggedFirstStream = false
    private var lastKeyframeRequestMs = 0L
    private var pushMode = false

    fun connect() {
        closed = false
        _state.value = ConnectionState.Connecting("正在获取连接凭据…")
        scope.launch {
            val endpoint = parseEndpoint(address)
            if (endpoint == null) {
                _state.value = ConnectionState.Failed("地址格式不正确，请填写主机地址，例如 192.168.1.10:40701")
                return@launch
            }
            val (host, port) = endpoint
            val device = runCatching { fetchDevice(host, port) }.getOrNull()
            val sessionToken = device?.token.orEmpty()
            if (sessionToken.isEmpty() && code.isBlank()) {
                _state.value = ConnectionState.Failed(
                    "无法从该主机自动获取连接凭据。请在首页填写主机的验证码后再连接。",
                )
                return@launch
            }
            _state.value = ConnectionState.Connecting("正在连接 ${host}:${port}…")
            openSocket(host, port, sessionToken, device?.deviceName.orEmpty())
        }
    }

    fun close() {
        closed = true
        pingJob?.cancel()
        welcomeJob?.cancel()
        pullJob?.cancel()
        statsJob?.cancel()
        socket?.close(1000, "client closed")
        socket = null
        video.release()
        _state.value = ConnectionState.Idle
    }

    /// Pointer motion in picture coordinates, already normalized to [0, 1].
    fun sendMove(nx: Double, ny: Double) {
        val x = String.format(java.util.Locale.US, "%.5f", nx.coerceIn(0.0, 1.0))
        val y = String.format(java.util.Locale.US, "%.5f", ny.coerceIn(0.0, 1.0))
        socket?.send("""{"type":"input","k":"move","x":$x,"y":$y}""")
    }

    /// A button press needs its position in the same message: the host keeps
    /// the last move, and a press for a stale position would land elsewhere.
    fun sendPress(nx: Double, ny: Double, button: Int) {
        val x = String.format(java.util.Locale.US, "%.5f", nx.coerceIn(0.0, 1.0))
        val y = String.format(java.util.Locale.US, "%.5f", ny.coerceIn(0.0, 1.0))
        val events = JSONArray()
            .put(JSONObject().put("k", "move").put("x", x.toDouble()).put("y", y.toDouble()))
            .put(JSONObject().put("k", "button").put("button", button).put("down", true))
        socket?.send(JSONObject().put("type", "input").put("events", events).toString())
    }

    fun sendRelease(button: Int) {
        val ok = socket?.send("""{"type":"input","k":"button","button":$button,"down":false}""")
        Log.i("MolinkInput", "release button=$button sent=$ok")
    }

    /// Two-finger scroll, in whole wheel notches. Same wire event the web
    /// client sends (`k: "wheel"`, positive dx/dy = right/down); the host
    /// keeps the fractional part itself, so one notch is one notch and a
    /// slow drag does not turn into a burst of full-speed wheel steps.
    fun sendWheel(dx: Int, dy: Int) {
        if (dx == 0 && dy == 0) return
        val sent = socket?.send("""{"type":"input","k":"wheel","dx":$dx,"dy":$dy}""")
        Log.i("MolinkInput", "wheel dx=$dx dy=$dy sent=$sent")
    }

    /// Text committed by the IME, sent as `k: "text"` so the host receives the
    /// characters the layout produced rather than key positions (a phone
    /// keyboard has no physical codes). The protocol caps one text event at
    /// 4096 UTF-8 bytes; longer commits split on code-point boundaries, and
    /// every chunk stays under the 64-event per-message limit.
    fun sendText(text: String) {
        if (text.isEmpty()) return
        for (chunk in utf8Chunks(text)) {
            val message = JSONObject().put("type", "input").put("k", "text").put("text", chunk)
            if (socket?.send(message.toString()) != true) {
                Log.w(TAG, "text send failed (${chunk.length} chars)")
                return
            }
        }
        Log.i("MolinkInput", "text ${text.length} chars")
    }

    /// A special key from the IME or the session toolbar. `code` is a browser
    /// `KeyboardEvent.code` (the host injects it as a physical key), so
    /// Backspace/Enter/Tab/arrows land the way they do on the desktop.
    fun sendKey(code: String, down: Boolean) {
        val event = JSONObject().put("k", "key").put("code", code).put("down", down)
        val sent = socket?.send(event.put("type", "input").toString())
        Log.i("MolinkInput", "key $code down=$down sent=$sent")
    }

    private fun utf8Chunks(text: String): List<String> {
        val chunks = ArrayList<String>(1)
        val current = StringBuilder()
        var bytes = 0
        var i = 0
        while (i < text.length) {
            val cp = text.codePointAt(i)
            val chars = Character.charCount(cp)
            val size = when {
                cp < 0x80 -> 1
                cp < 0x800 -> 2
                cp < 0x10000 -> 3
                else -> 4
            }
            if (bytes + size > TEXT_EVENT_MAX_BYTES && current.isNotEmpty()) {
                chunks.add(current.toString())
                current.setLength(0)
                bytes = 0
            }
            current.append(text, i, i + chars)
            bytes += size
            i += chars
        }
        if (current.isNotEmpty()) chunks.add(current.toString())
        return chunks
    }

    /// The session screen hands over its SurfaceView surface. A new surface
    /// means a new decoder chain, so the host is asked for a keyframe.
    fun attachVideoSurface(surface: Surface, width: Int, height: Int) {
        video.attach(surface, width, height)
        requestKeyframe()
    }

    fun detachVideoSurface() {
        video.detach()
    }

    /// The stream is stateful; after a new decoder or a chain break the host
    /// answers with a fresh keyframe. Throttled so a flapping surface cannot
    /// make the host encode a full-screen frame per request.
    fun requestKeyframe() {
        val now = android.os.SystemClock.elapsedRealtime()
        if (now - lastKeyframeRequestMs < KEYFRAME_REQUEST_GAP_MS) return
        lastKeyframeRequestMs = now
        socket?.send("""{"type":"request-keyframe"}""")
    }

    private fun openSocket(host: String, port: Int, sessionToken: String, hostName: String) {
        val url = "ws://$host:$port/ws/session"
        val request = Request.Builder().url(url).build()
        val ws = client.newWebSocket(request, object : WebSocketListener() {
            override fun onOpen(webSocket: WebSocket, response: Response) {
                if (closed) {
                    webSocket.close(1000, "client closed")
                    return
                }
                webSocket.send(helloJson(sessionToken))
                _state.value = ConnectionState.Connecting("已建立连接，等待主机确认…")
                welcomeJob?.cancel()
                welcomeJob = scope.launch {
                    delay(WELCOME_TIMEOUT_MS)
                    if (_state.value is ConnectionState.Connecting) {
                        _state.value = ConnectionState.Failed("主机没有响应，请确认地址和网络后重试。")
                        webSocket.close(1001, "welcome timeout")
                    }
                }
            }

            override fun onMessage(webSocket: WebSocket, text: String) {
                val message = runCatching { JSONObject(text) }.getOrNull() ?: return
                when (message.optString("type")) {
                    "welcome" -> {
                        welcomeJob?.cancel()
                        val session = parseWelcome(message, hostName)
                        pushMode = session.pushSupported
                        _state.value = ConnectionState.Connected(session)
                        startPing(webSocket)
                        // A pushed viewer gets a frame per capture tick; polling
                        // as well would make the host encode every frame twice.
                        if (!pushMode) startPull(webSocket)
                        // The decoder has no picture yet: a keyframe is the only
                        // frame it can start from.
                        webSocket.send("""{"type":"request-keyframe"}""")
                        startStats()
                    }
                    "pong" -> Unit
                    "error" -> {
                        val text = friendlyError(message.optString("code"), message.optString("message"))
                        _state.value = ConnectionState.Failed(text)
                        if (message.optString("code").isNotEmpty()) {
                            // Authentication and policy errors are final; the
                            // socket is not coming back on its own.
                            pingJob?.cancel()
                        }
                    }
                }
            }

            override fun onMessage(webSocket: WebSocket, bytes: ByteString) {
                val data = bytes.toByteArray()
                val packet = try {
                    decodePacket(data)
                } catch (e: Exception) {
                    Log.w(TAG, "bad packet: ${e.message}")
                    return
                }
                bytesSinceStats += data.size
                when (packet.type) {
                    Molk.TYPE_FRAME -> handleFrame(packet)
                    // Audio, file data and clipboard-file chunks arrive as
                    // binary packets; they land with their own stages.
                    else -> Unit
                }
            }

            override fun onFailure(webSocket: WebSocket, t: Throwable, response: Response?) {
                if (closed) return
                welcomeJob?.cancel()
                pingJob?.cancel()
                _state.value = ConnectionState.Failed(
                    if (response != null) {
                        "主机拒绝了连接（HTTP ${response.code}），请确认地址和验证码。"
                    } else {
                        "无法连接到主机，请确认对方在线、地址和端口正确。"
                    },
                )
            }

            override fun onClosed(webSocket: WebSocket, code: Int, reason: String) {
                if (closed) return
                welcomeJob?.cancel()
                pingJob?.cancel()
                _state.value = ConnectionState.Failed(
                    if (reason.isBlank()) "连接已断开。" else "连接已断开：${reason}",
                )
            }
        })
        socket = ws
    }

    /// Paints one tile frame, or hands one stream access unit to the decoder.
    private fun handleFrame(packet: MolkPacket) {
        framesSinceStats += 1
        val frame = try {
            parseFrame(packet.payload)
        } catch (e: Exception) {
            Log.w(TAG, "bad frame: ${e.message}")
            return
        }
        if (Molk.isStreamCodec(frame.codec)) {
            if (frame.tiles.isEmpty()) {
                // The host has no picture for this viewer right now (the
                // capture is between keyframes). Keep the last decoded frame.
                video.noteEmpty()
            } else {
                video.submit(frame.codec, frame.tiles[0].data, frame.keyframe)
                if (!loggedFirstStream) {
                    loggedFirstStream = true
                    Log.i(
                        TAG,
                        "stream seq=${frame.frameSeq} ${frame.width}x${frame.height} " +
                            "codec=${Molk.codecName(frame.codec)} keyframe=${frame.keyframe} " +
                            "bytes=${frame.tiles[0].data.size}",
                    )
                }
            }
            frameSignal.trySend(Unit)
            return
        }
        val applied = renderer.apply(frame)
        if (!loggedFirstFrame && frame.tiles.isNotEmpty()) {
            loggedFirstFrame = true
            Log.i(
                TAG,
                "frame seq=${frame.frameSeq} ${frame.width}x${frame.height} " +
                    "tiles=${frame.tiles.size} codec=${Molk.codecName(frame.codec)} " +
                    "keyframe=${frame.keyframe} applied=$applied",
            )
        }
        frameSignal.trySend(Unit)
    }

    /// The pull model: one `request-frame` per answered frame. The host owns
    /// the capture clock; sending the next request 18 ms after an answer keeps
    /// the picture at screen rate without flooding a static desktop.
    private fun startPull(ws: WebSocket) {
        pullJob?.cancel()
        pullJob = scope.launch {
            var lastPainted = -1L
            var lastChange = android.os.SystemClock.elapsedRealtime()
            while (!closed) {
                if (!ws.send("""{"type":"request-frame"}""")) break
                withTimeoutOrNull(PULL_TIMEOUT_MS) { frameSignal.receive() }
                val painted = renderer.paintedFrames
                val now = android.os.SystemClock.elapsedRealtime()
                if (painted != lastPainted) {
                    lastPainted = painted
                    lastChange = now
                }
                // A picture that has not changed for seconds is a host that
                // sends only empty frames (it encodes a video stream for other
                // viewers). Polling at 30 Hz then wastes radio time for
                // nothing, so slow down and keep a repair cadence.
                delay(if (now - lastChange > 3000) IDLE_POLL_MS else FRAME_INTERVAL_MS)
            }
        }
    }

    private fun startStats() {
        statsJob?.cancel()
        statsJob = scope.launch {
            while (!closed) {
                delay(1000)
                val bytes = bytesSinceStats
                val frames = framesSinceStats
                bytesSinceStats = 0
                framesSinceStats = 0
                val painted = renderer.paintedFrames + video.decodedFrames.get()
                idlePaintSeconds = if (painted == paintedSinceStats) idlePaintSeconds + 1 else 0
                paintedSinceStats = painted
                val videoWidth = video.width
                val videoHeight = video.height
                _stats.value = FrameStats(
                    fps = frames,
                    kbps = (bytes / 1024).toInt(),
                    painted = painted,
                    empty = renderer.emptyFrames + video.emptyFrames.get(),
                    idlePaintSeconds = idlePaintSeconds,
                    width = if (videoWidth > 0) videoWidth else renderer.width,
                    height = if (videoHeight > 0) videoHeight else renderer.height,
                    codec = video.lastCodec.ifEmpty { renderer.lastCodec },
                    decodeError = video.lastError,
                    streamPainted = video.decodedFrames.get(),
                )
                // The host's bitrate/QoS uses this to tell "the client is the
                // limit" from "the link is". A viewer that never reports looks
                // stuck at 0 fps and gets squeezed for no reason.
                socket?.send(
                    """{"type":"viewer","fps":$frames,"dropped":0,"rx":$bytes,"rtt":0}""",
                )
            }
        }
    }

    /// Periodic `ping` keeps NAT mappings alive and notices a dead host; the
    /// host answers `pong` from the same socket.
    private fun startPing(ws: WebSocket) {
        pingJob?.cancel()
        pingJob = scope.launch {
            while (!closed) {
                delay(PING_INTERVAL_MS)
                val payload = JSONObject().put("type", "ping").put("t", System.currentTimeMillis())
                if (!ws.send(payload.toString())) break
            }
        }
    }

    private fun helloJson(sessionToken: String): String {
        val hello = JSONObject()
            .put("type", "hello")
            .put("token", code.trim())
            .put("intent", "desktop")
            .put("seq_clock", true)
            .put("tile_deflate", true)
            .put("video_push", true)
            .put("h264_stream", true)
            .put("vp9_stream", true)
            .put("vp8_stream", true)
            .put("av1_native", false)
            .put("clipboard_stream", true)
            .put("clipboard_pull", true)
            .put("webrtc", false)
            .put("name", clientName)
            .put("client", "molink-android")
            .put("protocol", 1)
        if (sessionToken.isNotEmpty()) hello.put("session", sessionToken)
        return hello.toString()
    }

    private fun fetchDevice(host: String, port: Int): DeviceInfo {
        val builder = Request.Builder().url("http://$host:$port/api/device")
        // `10.0.2.2` is the emulator's alias for the development machine's
        // loopback; the core only serves device credentials when the Host
        // header names loopback as well, so say where the request really goes.
        if (host == "10.0.2.2") builder.header("Host", "127.0.0.1:$port")
        val http = client.newBuilder().readTimeout(6, TimeUnit.SECONDS).build()
        http.newCall(builder.build()).execute().use { response ->
            if (!response.isSuccessful) {
                Log.w(TAG, "device fetch failed: HTTP ${response.code}")
                error("device http ${response.code}")
            }
            val body = JSONObject(response.body?.string().orEmpty())
            return DeviceInfo(
                token = body.optString("token"),
                deviceName = body.optString("device_name"),
                version = body.optString("version"),
            )
        }
    }

    private fun parseWelcome(message: JSONObject, hostName: String): HostSession {
        val tiles = message.optJSONObject("tiles") ?: JSONObject()
        val codecs = mutableListOf<String>()
        message.optJSONArray("stream_codecs")?.let { array ->
            for (i in 0 until array.length()) codecs.add(array.optString(i))
        }
        return HostSession(
            session = message.optString("session"),
            protocol = message.optInt("protocol", 1),
            service = message.optString("service", "moLink Core"),
            version = message.optString("version"),
            screenWidth = tiles.optInt("screen_w"),
            screenHeight = tiles.optInt("screen_h"),
            tileWidth = tiles.optInt("tile_w"),
            tileHeight = tiles.optInt("tile_h"),
            tileCodec = tiles.optString("codec", "bgra"),
            captureBackend = tiles.optString("backend"),
            synthetic = tiles.optBoolean("synthetic"),
            videoMode = message.optString("video_mode", "tiles"),
            streamCodecs = codecs,
            pushSupported = message.optBoolean("video_push", false),
        )
    }

    private fun friendlyError(code: String, detail: String): String = when (code) {
        "invalid_token" -> "验证码不正确，请重新输入主机上显示的验证码。"
        "unauthorized" -> "主机拒绝了这个连接，请确认验证码。"
        "host_locked" -> "主机已锁定，请重新输入验证码。"
        "locked" -> "主机已锁定，请重新输入验证码。"
        "too_many_attempts" -> "尝试次数过多，请稍后再试。"
        "ip_banned" -> "本机地址已被主机暂时禁止连接。"
        "totp_required" -> "主机开启了两步验证，当前版本暂不支持。"
        "access_denied" -> "主机用户拒绝了这次连接。"
        "host_only_mode" -> "对方只允许作为主机，不接受远程连接。"
        else -> if (detail.isNotBlank()) "连接失败：$detail" else "连接失败，请稍后重试。"
    }

    /// Accepts `host`, `host:port`, or a full URL; the default port is the
    /// core's own 40701 so typing a bare address works.
    private fun parseEndpoint(value: String): Pair<String, Int>? {
        var text = value.trim()
            .removePrefix("ws://").removePrefix("wss://")
            .removePrefix("http://").removePrefix("https://")
            .trimEnd('/')
        if (text.isEmpty()) return null
        // Drop any path the user pasted along with the address.
        text = text.substringBefore('/')
        var host = text
        var port = DEFAULT_PORT
        if (text.startsWith("[")) {
            val end = text.indexOf(']')
            if (end < 0) return null
            host = text.substring(1, end)
            val rest = text.substring(end + 1)
            if (rest.startsWith(":")) port = rest.drop(1).toIntOrNull() ?: return null
        } else if (text.count { it == ':' } == 1) {
            host = text.substringBefore(':')
            port = text.substringAfter(':').toIntOrNull() ?: return null
        }
        if (host.isBlank() || port !in 1..65535) return null
        return host to port
    }

    private companion object {
        const val TAG = "MolinkConnection"
        const val DEFAULT_PORT = 40701
        const val PING_INTERVAL_MS = 5_000L
        const val WELCOME_TIMEOUT_MS = 8_000L
        /// Longest wait for the host to answer one frame pull. On timeout the
        /// loop asks again instead of stalling the picture.
        const val PULL_TIMEOUT_MS = 900L
        /// Gap between an answered pull and the next request, so an idle
        /// desktop is polled at ~30 Hz rather than as fast as the socket allows.
        const val FRAME_INTERVAL_MS = 18L
        /// Poll cadence once the picture has stopped changing (a host sending
        /// only empty frames): a repair check rather than a frame clock.
        const val IDLE_POLL_MS = 500L
        /// Asking for a keyframe re-encodes a whole screen frame; a surface
        /// that flaps must not turn that into a per-frame cost.
        const val KEYFRAME_REQUEST_GAP_MS = 700L
        /// One `text` input event carries at most 4096 UTF-8 bytes.
        const val TEXT_EVENT_MAX_BYTES = 4096
    }
}
