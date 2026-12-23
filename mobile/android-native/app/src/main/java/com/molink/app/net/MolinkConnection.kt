package com.molink.app.net

import android.content.Context
import android.os.Build
import android.os.SystemClock
import android.util.Log
import android.view.Surface
import com.molink.app.render.AudioFocusEvent
import com.molink.app.render.AudioSpec
import com.molink.app.render.DecoderSupport
import com.molink.app.render.ScreenRenderer
import com.molink.app.render.SessionAudio
import com.molink.app.render.VideoDecoder
import com.molink.app.store.AppSettings
import com.molink.app.store.NetworkRetry
import com.molink.app.store.RecoveryProbe
import com.molink.app.store.RecoveryStatus
import com.molink.app.transfer.FileErrors
import com.molink.app.transfer.FileTransfer
import kotlinx.coroutines.CoroutineScope
import kotlinx.coroutines.Dispatchers
import kotlinx.coroutines.Job
import kotlinx.coroutines.SupervisorJob
import kotlinx.coroutines.channels.Channel
import kotlinx.coroutines.delay
import kotlinx.coroutines.flow.MutableStateFlow
import kotlinx.coroutines.flow.StateFlow
import kotlinx.coroutines.flow.asStateFlow
import kotlinx.coroutines.flow.collect
import kotlinx.coroutines.launch
import kotlinx.coroutines.withContext
import kotlinx.coroutines.withTimeoutOrNull
import okhttp3.OkHttpClient
import okhttp3.Request
import okhttp3.Response
import okhttp3.WebSocket
import okhttp3.WebSocketListener
import okio.ByteString
import okio.ByteString.Companion.toByteString
import org.json.JSONArray
import org.json.JSONObject
import java.net.InetSocketAddress
import java.net.Socket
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
    /// The host's clipboard service is up and this session may read and write
    /// it (`welcome.clipboard`). A host without it answers `not_implemented`.
    val clipboardSupported: Boolean = false,
    /// `welcome.clipboard_pull`: the host can hand out the files on its
    /// clipboard by `(id, offset, length)` instead of a host path. A host
    /// without it still announces file lists, but the phone cannot take them.
    val clipboardPull: Boolean = false,
    /// `welcome.audio`: the host has a desktop audio source this session may
    /// hear. `audioFormat` is the PCM shape it will send (48 kHz stereo here).
    val audio: Boolean = false,
    val audioFormat: AudioSpec? = null,
    /// What this session may do, from `welcome.capabilities`. A host set to
    /// 「仅查看」/`view_only` grants the picture and sound but no input, no
    /// clipboard and no files; the session page hides the controls instead of
    /// sending messages the host answers with `forbidden`.
    val caps: SessionCaps = SessionCaps.all,
)

/// The host's current text clipboard, as announced on connect and whenever it
/// changes (`clipboard-sync`), plus the result of this phone's last request.
/// `revision` only moves when a new value arrives, so the screen can copy each
/// new value to the phone's own clipboard exactly once.
data class ClipboardState(
    val remoteText: String = "",
    val remoteAt: Long = 0L,
    val revision: Long = 0L,
    val notice: String = "",
    val noticeError: Boolean = false,
    /// The files the host announced on its clipboard (protocol 4.9). Empty
    /// whenever the host's clipboard holds text instead.
    val files: List<HostClipboardFile> = emptyList(),
)

/// Whether this session can play the host's desktop audio, and whether it is
/// playing now. The host announces the capability and the PCM format in
/// `welcome`; the phone asks for the stream only while its picture is on
/// screen, exactly like the video-push lease.
data class AudioState(
    /// `welcome.audio`: the host has an audio source and this session may hear it.
    val available: Boolean = false,
    /// The PCM shape the host declared, before the first `audio started` reply.
    val format: AudioSpec? = null,
    /// True between our `start` and the matching `stop`.
    val playing: Boolean = false,
    /// The user turned sound off in the 画面 panel. Persisted app-wide, so a
    /// silent phone stays silent across sessions and restarts.
    val muted: Boolean = false,
    /// The phone took audio for a call or another app. A transient pause keeps
    /// the stream and resumes on focus gain; a permanent loss stops it and the
    /// panel says how to bring it back.
    val pausedByFocus: Boolean = false,
    /// A refusal from the host (`audio_unavailable` / an unsupported format).
    val notice: String = "",
)


sealed interface ConnectionState {
    data object Idle : ConnectionState
    data class Connecting(val message: String) : ConnectionState
    data class Connected(val session: HostSession) : ConnectionState

    /// The socket died on its own and the client is waiting to try again. The
    /// last picture stays on screen meanwhile, so a short drop is a banner
    /// rather than a black session.
    data class Reconnecting(val attempt: Int, val reason: String) : ConnectionState

    /// `needsCode`: the host refused the credentials (locked, stale code, or it
    /// will not hand out a local token to this phone). The session page offers
    /// a verification-code box for exactly those cases; a host that is merely
    /// offline wants a retry, not a code.
    ///
    /// `needsTotp`: the code was accepted and the host then asked for its
    /// second factor (`totp_required`), or the six digits were wrong/expired
    /// (`invalid_totp`). Those digits come from the host user's authenticator
    /// app, not from the host screen, so they get their own box.
    data class Failed(
        val message: String,
        val needsCode: Boolean = false,
        val needsTotp: Boolean = false,
        /// Which knob a user has to turn, at the granularity a notification
        /// row has room for. `message` stays the full sentence for the
        /// session page; the shade shows a four-character summary instead of
        /// repeating advice that starts with "请在主机上…".
        val kind: FailureKind = FailureKind.Unknown,
    ) : ConnectionState
}

/// Why a session is not connected, coarse enough to name in one notification
/// line. Only the kinds a user can act on differently are kept apart.
enum class FailureKind {
    /// Nothing answered: host offline, wrong address, or blocked by a firewall.
    Offline,
    /// The host answered and closed the door (LAN access switched off).
    AccessDenied,
    /// A device ID that the directory could not turn into an address.
    Directory,
    /// The typed text was not an address or an ID at all.
    BadAddress,
    /// The host refused the session after the socket was up.
    HostRefused,
    Unknown,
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
    /// Decoded stream frames in the last second. The panel uses it to tell a
    /// live stream from one the previous preset left behind: the cumulative
    /// counter never goes back to zero when the path switches to tiles.
    val streamFps: Int = 0,
    /// Smoothed round-trip time from the session's ping/pong. Null until the
    /// first pong (or after a reconnect), so the toolbar shows nothing rather
    /// than a zero it did not measure.
    val latencyMs: Int? = null,
    /// True while the newest picture came from the decoder rather than the
    /// tile path. A host moves a viewer between the two when the preset
    /// changes (无损 is BGRA tiles), and stall repair only applies to the
    /// stream side.
    val streamLive: Boolean = false,
    /// True while the client is still asking a stalled stream for a keyframe;
    /// false once the bounded repair budget is spent.
    val repairing: Boolean = false,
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
    context: Context,
    private val address: String,
    code: String = "",
    private val clientName: String = defaultClientName(),
) {
    /// The verification code this session presents. It is not fixed at
    /// construction: a host that locks itself after an idle period (or a phone
    /// that could not read the host's local token) answers `host_locked`, and
    /// the session page lets the user type the code shown on the host screen
    /// without leaving the session -- see [submitCode].
    @Volatile
    private var code: String = code
    /// The six-digit second factor, once the host asked for it. Kept in memory
    /// only: a TOTP code is good for 30 s and belongs to one login, so saving
    /// it would hand a later cold start a credential that already expired.
    @Volatile
    private var totp: String = ""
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

    /// App-wide preferences this session honours: whether to ask for the
    /// video stream at all, and whether a file may cross a cellular link.
    private val settings = AppSettings(context)

    /// Turns a device ID into today's address when the user dialled by ID.
    /// The URL is read on every lookup, so changing the server in settings
    /// affects the next reconnect without rebuilding the session.
    private val directory = DirectoryLookup(
        baseUrl = { settings.idServer() },
        trustSelfSigned = { settings.trustIdServerCert() },
    )


    /// Uploads and downloads over this session. The lambdas read the live
    /// socket, so a transfer started after a reconnect uses the new one.
    val files = FileTransfer(
        context,
        address = address,
        sendJson = { message -> socket?.send(message.toString()) == true },
        sendBinary = { bytes -> socket?.send(bytes.toByteString()) == true },
    )

    private val _stats = MutableStateFlow(FrameStats())
    val stats: StateFlow<FrameStats> = _stats.asStateFlow()

    /// `elapsedRealtime()` of the last real picture frame (tile or stream),
    /// 0 before the first picture or between sessions. The session page polls
    /// this for its 5 s slow-sampling watermark; empty heartbeats never move
    /// it.
    fun lastPictureAt(): Long = lastPictureAtMs

    /// `elapsedRealtime()` when the current socket said `welcome`, null while
    /// there is no live session. The detail page shows the length of *this*
    /// connection; a reconnect starts a new one, so a dropped link is not
    /// silently reported as an hour-long session.
    private val _connectedAt = MutableStateFlow<Long?>(null)
    val connectedAt: StateFlow<Long?> = _connectedAt.asStateFlow()

    /// Round-trip time in milliseconds, smoothed over the last few `ping`s. The
    /// host echoes the ping's own timestamp, so this is the real link latency
    /// and not a guess; the toolbar shows it and the host's bitrate policy
    /// receives it in the viewer stats.
    private val _latency = MutableStateFlow<Int?>(null)
    val latency: StateFlow<Int?> = _latency.asStateFlow()

    /// The host's text clipboard and the last clipboard notice. The remote
    /// text is what the screen mirrors into the phone clipboard; `revision`
    /// distinguishes "the host clipboard changed" from a recomposition.
    private val _clipboard = MutableStateFlow(ClipboardState())
    val clipboard: StateFlow<ClipboardState> = _clipboard.asStateFlow()
    private var clipboardRevision = 0L
    /// When this phone last asked the host about its clipboard. A `forbidden`
    /// error arriving right afterwards belongs to that request; one that
    /// arrives later is a capability problem of some other feature.
    private var lastClipboardOpAt = 0L

    /// The host's desktop audio. `listening` mirrors the session page being
    /// resumed, `muted` is the user's app-wide switch; the stream is requested
    /// only when both say yes and the host announced the capability.
    private val audioPlayer = SessionAudio(context) { event -> onAudioFocus(event) }
    private val _audio = MutableStateFlow(AudioState(muted = !settings.soundEnabled()))
    val audio: StateFlow<AudioState> = _audio.asStateFlow()
    private var listening = false

    /// The picture policy: the tier the user picked (persisted per host), the
    /// transport under it, and what the host actually applied. `auto` resolves
    /// here so a Wi-Fi session gets `hd` while a cellular one gets a 2.5 Mbps
    /// custom plan, without either touching the other's viewer.
    private val qualityStore = QualityStore(context)
    private val networkMonitor = NetworkMonitor(context)
    private val _quality = MutableStateFlow(
        QualityState(tier = qualityStore.tier(address), network = networkMonitor.kind.value),
    )
    val quality: StateFlow<QualityState> = _quality.asStateFlow()

    /// The screens this host can capture and the one it captures now. Only a
    /// multi-monitor host fills this in; the picker stays hidden otherwise.
    private val _displays = MutableStateFlow(DisplayState())
    val displays: StateFlow<DisplayState> = _displays.asStateFlow()

    init {
        // 仅 Wi-Fi 传文件: refuse a queue entry on a cellular link, where the
        // user has said a file must not cost mobile data. Read live, so the
        // setting applies to the next transfer without a reconnect.
        files.transferGuard = {
            if (settings.wifiOnlyTransfers() && networkMonitor.kind.value == NetworkKind.CELLULAR) {
                "已开启「仅 Wi-Fi 传文件」，当前是移动网络：连上 Wi-Fi 后再传。"
            } else {
                null
            }
        }
    }

    private var socket: WebSocket? = null
    /// Logged once per socket: a tap on a 「仅查看」 picture would otherwise
    /// print one line per finger move.
    private var inputBlockedLogged = false
    private var pingJob: Job? = null
    private var welcomeJob: Job? = null
    private var pullJob: Job? = null
    private var statsJob: Job? = null
    private var reconnectJob: Job? = null
    private var closed = false
    /// True once the host rejected the credentials. Reconnecting would only
    /// burn attempts against the same code, so the screen asks for a new one.
    private var fatal = false
    /// True once the current socket said `welcome`. A socket that dies before
    /// that never had a session; the host may have closed it at accept time
    /// because LAN access is off, which is a policy answer, not a flaky link.
    private var welcomed = false
    /// Consecutive failed attempts; reset by every welcome.
    private var attempt = 0
    /// Quick retries of the very first `/api/device` probe when the host did
    /// not answer at all. Separate from `attempt`, which counts reconnects of
    /// a socket that was already up.
    private var probeAttempts = 0
    /// Bumped for every socket. Callbacks from a cancelled socket carry an old
    /// generation and are ignored, so a late `onFailure` cannot schedule a
    /// reconnect for a session that is already being replaced.
    private var socketGeneration = 0
    /// Last time any message arrived. A phone that moved networks keeps a
    /// socket that looks open but is dead; silence is the only signal.
    private var lastRxAt = 0L
    // One token per answered frame pull; CONFLATED so a burst can never pile
    // up and make the loop send requests faster than the host answers.
    private val frameSignal = Channel<Unit>(Channel.CONFLATED)
    private var bytesSinceStats = 0L
    private var framesSinceStats = 0
    private var paintedSinceStats = 0L
    private var idlePaintSeconds = 0
    private var loggedFirstFrame = false
    private var loggedFirstStream = false
    /// True when the newest frame was a stream access unit, false when it was
    /// a tile. A preset switch can move the viewer between the two routes.
    @Volatile
    private var streamPath = false
    /// Per-cell capture stamp (epoch microseconds) of the newest pixels this
    /// session painted for a 128 px screen cell; key = (row << 32) | col.
    /// Written on the socket thread when a tile frame lands and read when the
    /// host's `tile_clock` arrives, so the lock guards both directions.
    private val tileAppliedLock = Any()
    private val tileAppliedAt = HashMap<Long, Long>()
    /// True once this socket's session painted a picture (tile or stream), so
    /// a `tile_clock` before the first picture does not ask for tiles.
    @Volatile
    private var hasImage = false
    /// When the last `request-tiles` went out from the tile clock. One per
    /// second at most: the host sends one clock per second.
    private var lastClockRequestMs = 0L
    /// `elapsedRealtime()` of the last real picture frame (tile or stream).
    /// Empty heartbeats do not advance it; the 5 s slow-sampling watermark
    /// counts from here.
    @Volatile
    private var lastPictureAtMs = 0L
    private var lastKeyframeRequestMs = 0L
    /// The plan of the last `session-preset` this viewer sent, so its
    /// acknowledgement can be read against what was actually asked for (the
    /// `actual` block names the encoder that ran, which lags a switch).
    private var lastPresetPlan: PresetPlan? = null
    /// When a preset reply put this viewer back on the video stream after the
    /// tile path; the first stream picture that follows logs how long the wait
    /// was, and a still picture is what the user sees until then.
    private var streamWaitSinceMs = 0L
    private var streamWaitPreset = ""
    /// The stalled-picture repair: how many keyframes were asked for since the
    /// last painted frame, and when the last ask went out. A stream whose host
    /// stopped encoding (secure desktop, capture restart) leaves the socket
    /// healthy and the picture frozen; one keyframe request per few seconds
    /// brings it back without turning into a request storm.
    private var repairAsks = 0
    private var lastRepairAskMs = 0L
    private var pushMode = false
    /// True while the session page is actually on screen. The host pushes
    /// frames on its own clock only for a viewer that renews this lease, so a
    /// session left on the home page (or the phone in a pocket) stops costing
    /// the host an encode per tick instead of streaming to nobody.
    private var watching = false
    private var watchLeaseJob: Job? = null
    /// The link this session was on when it gave up. An automatic retry is
    /// only honest if the phone has since moved to a different one.
    @Volatile
    private var failedOnKind: NetworkKind? = null
    /// Where the last attempt was dialling. A failed card probes this address
    /// with one bare TCP connect before spending a real reconnect on it, so a
    /// host that is still down is not turned into a retry loop.
    @Volatile
    private var lastHost: String? = null
    @Volatile
    private var lastPort: Int = 0
    private var recoveryJob: Job? = null
    /// The background probe behind a failed card. Published so the card can
    /// say "自动探测将在 N 秒后再试一次" instead of looking stuck, which is
    /// exactly when a user would spend a manual retry on a host that is
    /// already being watched.
    private val _recovery = MutableStateFlow(RecoveryStatus())
    val recovery: StateFlow<RecoveryStatus> = _recovery.asStateFlow()

    init {
        // Remember which link the session died on, so a later automatic retry
        // knows the phone actually changed networks instead of re-dialling a
        // dead host on the same one. A failed card also starts the slow
        // reachability probe: the same link may outlive a router reboot or a
        // host restart, and that recovery must not need a tap.
        scope.launch {
            _state.collect { state ->
                if (state is ConnectionState.Failed) {
                    failedOnKind = networkMonitor.kind.value
                    startRecoveryProbe()
                } else {
                    stopRecoveryProbe()
                }
            }
        }
        // A phone that moves between Wi-Fi and cellular must not keep the
        // plan it picked on the other link. Only `auto` follows the network;
        // a tier the user pinned by hand is a deliberate choice and stays.
        scope.launch {
            networkMonitor.kind.collect { kind ->
                val before = _quality.value
                _quality.value = before.copy(network = kind)
                // A link that went away is not a slow host: the socket cannot
                // recover on its own, and waiting out the 15 s silence
                // watchdog leaves a frozen picture with no hint why.
                if (kind == NetworkKind.NONE && socket != null && !closed) {
                    scheduleReconnect("网络已断开")
                    return@collect
                }
                if (before.network == NetworkKind.NONE &&
                    kind != NetworkKind.NONE &&
                    _state.value is ConnectionState.Reconnecting
                ) {
                    // The phone is online again: don't keep the user waiting
                    // out a backoff step that can be 8 s long.
                    Log.i(TAG, "network back (${kind.label}), reconnect now")
                    retryNow()
                }
                // A card that already gave up sits outside the backoff loop:
                // it has no job to hurry along. A link change is the one signal
                // that the reason it failed may no longer be there, so the
                // session rebuilds itself instead of waiting for a tap.
                if (before.network != kind &&
                    NetworkRetry.isWorthRetrying(_state.value, failedOnKind, kind)
                ) {
                    Log.i(
                        TAG,
                        "network ${before.network.label} -> ${kind.label}," +
                            " retry failed session (failed on ${failedOnKind?.label})",
                    )
                    retryNow()
                }
                if (before.tier == QualityTier.AUTO &&
                    before.network != kind &&
                    kind != NetworkKind.NONE &&
                    socket != null &&
                    _state.value is ConnectionState.Connected
                ) {
                    sendPreset()
                }
            }
        }
    }

    /// The quality picker's only action. The choice is stored per host so the
    /// next connect starts where the user left it, and applied immediately if
    /// a session is live.
    fun selectQuality(tier: QualityTier) {
        qualityStore.saveTier(address, tier)
        _quality.value = _quality.value.copy(tier = tier, error = null)
        sendPreset()
    }

    /// Ask the host to capture another screen. The host answers with a
    /// `display` message and a keyframe. The choice is host-wide -- it also
    /// moves every other viewer of this machine -- so the picker says that
    /// before the tap, and the row stays "正在切换…" until the answer lands.
    fun selectDisplay(index: Int) {
        val state = _displays.value
        if (!state.switchable) return
        val target = state.displays.firstOrNull { it.index == index } ?: return
        if (index == state.current) return
        val sent = socket?.send("""{"type":"display","index":$index}""") == true
        Log.i(TAG, "display select ${target.label()} sent=$sent")
        if (sent) _displays.value = state.copy(pending = index)
    }

    /// Sends the resolved plan for the current tier and transport. Every field
    /// is explicit, so a host that only knows the preset name and a host that
    /// honours the resolved values both end up with the same picture.
    private fun sendPreset() {
        val ws = socket ?: return
        val state = _quality.value
        val plan = planFor(state.tier, state.network)
        lastPresetPlan = plan
        val sent = ws.send(plan.toJson().toString())
        Log.i(TAG, "preset ${state.tier.wire} on ${state.network.label} -> ${plan.preset} sent=$sent")
    }

    private fun applyPresetReply(message: JSONObject) {
        if (!message.optBoolean("applied")) return
        val actual = message.optJSONObject("actual") ?: JSONObject()
        val applied = AppliedPreset(
            preset = message.optString("preset"),
            fps = actual.optInt("fps"),
            quality = actual.optString("quality"),
            format = actual.optString("format"),
            chroma = actual.optString("chroma"),
            codec = actual.optString("codec"),
        )
        _quality.value = _quality.value.copy(applied = applied, error = null)
        Log.i(
            TAG,
            "preset applied ${applied.preset}: ${applied.codec} ${applied.fps}fps " +
                "${applied.format}/${applied.chroma} q=${applied.quality}",
        )
        // The ack names whichever encoder ran at that instant, so the plan the
        // viewer actually sent decides whether this reply moves the picture
        // back onto the stream.
        val plan = lastPresetPlan
        val painted = renderer.paintedFrames > 0 || video.decodedFrames.get() > 0
        if (plan != null && presetNeedsKeyframe(plan.format, streamPath, painted, watching)) {
            streamWaitSinceMs = SystemClock.elapsedRealtime()
            streamWaitPreset = plan.preset
            Log.i(TAG, "preset ${plan.preset} back on the stream: request-keyframe")
            requestKeyframe()
        }
    }

    fun connect() {
        if (!closed && _state.value is ConnectionState.Connected) return
        scope.launch { beginSession() }
    }

    /// Ask the host for its current text clipboard. The host also announces it
    /// on connect and after every change, so this is the manual refresh. A host
    /// that can hand out clipboard files gets the file list asked for as well:
    /// the panel shows both and the answer names which one the clipboard holds.
    fun requestClipboard() {
        val session = (_state.value as? ConnectionState.Connected)?.session
        if (session != null && !session.clipboardSupported) {
            noteClipboard("这台主机没有启用剪贴板。", error = true)
            return
        }
        lastClipboardOpAt = SystemClock.elapsedRealtime()
        val ws = socket
        if (ws == null || !ws.send("""{"type":"clipboard","action":"get"}""")) {
            noteClipboard("连接还没建立，稍后再试。", error = true)
            return
        }
        // A host without `clipboard_pull` cannot serve the bytes, but asking
        // still tells the panel what its clipboard holds, so the user sees a
        // file list instead of an empty text box.
        ws.send("""{"type":"clipboard","action":"files"}""")
        noteClipboard("正在读取主机剪贴板…")
    }

    /// Put the phone's text on the host clipboard. The host applies it to its
    /// own OS clipboard; every other viewer sees it through `clipboard-sync`.
    fun sendClipboard(text: String) {
        val reason = ClipboardText.sendable(text)
        if (reason != null) {
            noteClipboard(reason, error = true)
            return
        }
        lastClipboardOpAt = SystemClock.elapsedRealtime()
        val message = JSONObject()
            .put("type", "clipboard")
            .put("action", "set")
            .put("text", text)
        val sent = socket?.send(message.toString()) == true
        if (!sent) {
            noteClipboard("连接还没建立，文本没有发送。", error = true)
            return
        }
        Log.i(TAG, "clipboard -> host ${ClipboardText.summary(text)}")
        noteClipboard("已发送到主机剪贴板（${ClipboardText.summary(text)}）。")
    }

    /// One `clipboard`/`clipboard-sync` message: a text value, a file list, or
    /// an empty answer. A file list replaces the text (the host clipboard holds
    /// one or the other), so the panel never shows yesterday's text next to
    /// today's files. The revision is not bumped: the screen mirrors text into
    /// the phone clipboard, and an empty string there would wipe it.
    private fun onClipboard(message: JSONObject) {
        val array = message.optJSONArray("files")
        if (array != null) {
            val files = ArrayList<HostClipboardFile>(array.length())
            for (i in 0 until array.length()) {
                val item = array.optJSONObject(i) ?: continue
                val file = HostClipboardFile(
                    id = item.optInt("id"),
                    name = item.optString("name").ifBlank { "文件" },
                    size = item.optLong("size", -1L),
                )
                if (file.pullable) files.add(file)
            }
            if (files.isEmpty()) {
                // Every id list is followed by a legacy path-only list (the
                // entries have no `id`), and a clipboard that changed to text
                // announces no files at all. Neither can be pulled, so keep the
                // list the id announcement just set instead of blanking it.
                Log.i(TAG, "clipboard <- host file list without ids (${array.length()}), keeping list")
                return
            }
            val pull = (_state.value as? ConnectionState.Connected)?.session?.clipboardPull == true
            _clipboard.value = _clipboard.value.copy(
                files = files,
                remoteText = "",
                remoteAt = System.currentTimeMillis(),
                notice = if (files.isNotEmpty() && !pull) {
                    "主机剪贴板是文件，这台主机不支持直接取回。"
                } else {
                    ""
                },
                noticeError = false,
            )
            Log.i(TAG, "clipboard <- host files=${files.size} pull=$pull")
            return
        }
        if (!message.has("text")) return
        val text = message.optString("text")
        if (isFileUriList(text)) {
            // The same copy also arrives as its raw `text/uri-list` text. It is
            // a file clipboard, not text the user could paste, and letting it
            // through would wipe the file list on every announcement.
            Log.i(TAG, "clipboard <- host uri-list text, files=${_clipboard.value.files.size}")
            return
        }
        clipboardRevision += 1
        val waiting = _clipboard.value.notice.startsWith("正在读取")
        _clipboard.value = _clipboard.value.copy(
            remoteText = text,
            files = emptyList(),
            remoteAt = System.currentTimeMillis(),
            revision = clipboardRevision,
            // The refresh landed: the "reading…" line must not outlive it.
            notice = if (waiting) "" else _clipboard.value.notice,
        )
        Log.i(TAG, "clipboard <- host ${ClipboardText.summary(text)}")
    }

    private fun noteClipboard(text: String, error: Boolean = false) {
        _clipboard.value = _clipboard.value.copy(notice = text, noticeError = error)
    }

    private fun clipboardErrorText(code: String): String = when (code) {
        "not_implemented" -> "这台主机没有启用剪贴板。"
        "forbidden" -> "这个会话不允许使用剪贴板。"
        "clipboard_too_large" -> "文本超过 192 KB，主机不接受。"
        "bad_clipboard" -> "主机不理解这次剪贴板请求。"
        else -> "剪贴板操作失败（$code）。"
    }

    /// The session page reports whether its picture is being looked at. The
    /// host pushes frames on its own clock only while it holds a fresh lease:
    /// `on` starts the clock and is renewed every 10 s (the host forgets it
    /// after 15 s), `off` stops it at once. A hidden session keeps its socket
    /// and its last picture, but costs the host nothing while it is away.
    fun setWatching(watching: Boolean) {
        if (this.watching == watching) return
        this.watching = watching
        Log.i(TAG, "watching=$watching")
        // Coming back to the page is a fresh look at the picture: a stall that
        // spent its repair budget while the page was hidden gets a new one.
        if (watching) {
            repairAsks = 0
            lastRepairAskMs = 0L
        } else {
            // A hidden page is not waiting for a picture; the surface attach on
            // return starts the measurement again.
            streamWaitSinceMs = 0L
        }
        // The welcome handler sends the current state once the host has
        // confirmed push; before that there is no session to address.
        if (!pushMode || _state.value !is ConnectionState.Connected) return
        sendWatching(watching)
        if (watching) startWatchLease() else stopWatchLease()
    }

    private fun sendWatching(on: Boolean) {
        val sent = socket?.send("""{"type":"video-push","on":$on}""") == true
        Log.i(TAG, "video-push on=$on sent=$sent")
    }

    /// The lease is 15 s on the host side; renew well inside it so a slow
    /// tick or a short stall never makes the picture stop unannounced.
    private fun startWatchLease() {
        watchLeaseJob?.cancel()
        watchLeaseJob = scope.launch {
            while (!closed) {
                delay(WATCH_LEASE_RENEW_MS)
                if (!pushMode || !watching) break
                sendWatching(true)
            }
        }
    }

    private fun stopWatchLease() {
        watchLeaseJob?.cancel()
        watchLeaseJob = null
    }

    /// The session page reports whether its picture is on screen. Audio uses
    /// the same signal as the frame lease: a session left on the home page
    /// must not keep playing the host's sound, and the host should not keep
    /// capturing it.
    fun setListening(on: Boolean) {
        if (listening == on) return
        listening = on
        // Coming back to the page is a fresh request for sound: a permanent
        // focus loss earlier cleared the track, and this is the cheap way back
        // without hunting for the panel switch.
        if (on && _audio.value.pausedByFocus) {
            _audio.value = _audio.value.copy(pausedByFocus = false)
        }
        Log.i(TAG, "listening=$on")
        applyAudio()
    }

    /// The 画面 panel's sound switch. Off stops the stream at once and is
    /// remembered for later sessions; on asks again if the page is up.
    fun setSoundMuted(muted: Boolean) {
        if (_audio.value.muted == muted) return
        settings.setSoundEnabled(!muted)
        _audio.value = _audio.value.copy(
            muted = muted,
            pausedByFocus = if (muted) _audio.value.pausedByFocus else false,
        )
        Log.i(TAG, "sound muted=$muted")
        applyAudio()
    }

    /// Focus changes arrive on the main thread from [SessionAudio]. A transient
    /// pause only touches the panel copy; a permanent loss also tells the host
    /// to stop capturing, since nothing here will play it.
    private fun onAudioFocus(event: AudioFocusEvent) {
        when (event) {
            AudioFocusEvent.Paused -> {
                _audio.value = _audio.value.copy(pausedByFocus = true)
                Log.i(TAG, "audio paused for focus (transient)")
            }
            AudioFocusEvent.PausedForGood -> {
                _audio.value = _audio.value.copy(pausedByFocus = true, playing = false)
                socket?.send("""{"type":"audio","action":"stop"}""")
                Log.i(TAG, "audio stopped: another app owns audio focus")
            }
            AudioFocusEvent.Resumed -> {
                _audio.value = _audio.value.copy(pausedByFocus = false)
                Log.i(TAG, "audio resumed after focus gain")
            }
        }
    }

    private fun applyAudio() {
        val state = _audio.value
        val connected = _state.value is ConnectionState.Connected
        val want = listening && !state.muted && state.available && connected &&
            !state.pausedByFocus
        if (want && !state.playing) {
            val sent = socket?.send("""{"type":"audio","action":"start"}""") == true
            Log.i(TAG, "audio start sent=$sent")
            if (sent) _audio.value = _audio.value.copy(playing = true, notice = "")
        } else if (!want && state.playing) {
            socket?.send("""{"type":"audio","action":"stop"}""")
            Log.i(TAG, "audio stop")
            audioPlayer.stop()
            _audio.value = _audio.value.copy(playing = false)
        }
    }

    /// `audio` / `started` / `stopped` / `resume`. The `resume` marker arrives
    /// on the control channel before its first packet; the packet's own resume
    /// flag is the same signal when the two travel apart.
    private fun onAudioMessage(message: JSONObject) {
        when (message.optString("action")) {
            "started" -> {
                val rate = message.optInt("sample_rate", message.optInt("rate", 0))
                val channels = message.optInt("channels", 0)
                val bits = message.optInt("bits", 16)
                val announced = if (rate > 0 && channels > 0) AudioSpec(rate, channels, bits) else null
                val format = announced ?: _audio.value.format
                if (format == null) {
                    Log.w(TAG, "audio started without a format")
                    _audio.value = _audio.value.copy(playing = false, notice = "主机没有说明音频格式。")
                    return
                }
                val started = audioPlayer.start(format)
                _audio.value = _audio.value.copy(
                    playing = started,
                    format = format,
                    pausedByFocus = false,
                    notice = when {
                        !format.supported ->
                            "手机的音频无法播放主机的 ${format.label()} 声音。"
                        !started -> "其它应用正在使用声音，暂时无法播放主机的声音。"
                        else -> ""
                    },
                )
                Log.i(TAG, "audio started ${format.sampleRate}Hz ${format.channels}ch ${format.bits}bit")
            }
            "stopped" -> {
                audioPlayer.stop()
                _audio.value = _audio.value.copy(playing = false)
                Log.i(TAG, "audio stopped (host)")
            }
            "resume" -> {
                val rate = message.optInt("rate", 0)
                val channels = message.optInt("channels", 0)
                val current = _audio.value.format
                if (rate > 0 && channels > 0 && current != null &&
                    (rate != current.sampleRate || channels != current.channels)
                ) {
                    val next = current.copy(sampleRate = rate, channels = channels)
                    Log.i(TAG, "audio format changed to ${next.label()}")
                    val restarted = audioPlayer.start(next)
                    _audio.value = _audio.value.copy(format = next, playing = restarted)
                } else {
                    audioPlayer.clearBuffer()
                }
            }
        }
    }

    /// Called by the connection banner: skip the remaining backoff and try the
    /// host again now. Also clears a credential failure, because the user may
    /// have changed the code on the home screen since.
    fun retryNow() {
        if (closed) return
        reconnectJob?.cancel()
        scope.launch { beginSession() }
    }

    /// A verification code typed on the session page. The host locks itself
    /// after an idle period, and a phone that cannot read the host's local
    /// token never had one; both end in `host_locked` / "no credentials", and
    /// the only way on is the code the host shows on its own screen. The code
    /// is kept for the rest of this runtime, so later reconnects and drops use
    /// it too, and the connection is re-established from scratch.
    fun submitCode(value: String) {
        code = value.trim()
        if (closed) return
        Log.i(TAG, "code submitted (${code.length} chars)")
        reconnectJob?.cancel()
        scope.launch { beginSession() }
    }

    /// The six digits from the host user's authenticator app. The host answers
    /// `totp_required` after accepting the code and keeps the socket open, but
    /// every reconnect here starts a fresh hello anyway, so the same path that
    /// carries a typed verification code carries this one too: the digits are
    /// remembered for this runtime and the session is rebuilt from scratch.
    fun submitTotp(value: String) {
        totp = value.trim()
        if (closed) return
        // Length only: a one-time code must not land in logcat.
        Log.i(TAG, "totp submitted (${totp.length} digits)")
        reconnectJob?.cancel()
        scope.launch { beginSession() }
    }

    private suspend fun beginSession() {
        closed = false
        fatal = false
        attempt = 0
        probeAttempts = 0
        cleanupSocket()
        _state.value = ConnectionState.Connecting("正在获取连接凭据…")
        attemptConnect()
    }

    fun close() {
        closed = true
        reconnectJob?.cancel()
        stopRecoveryProbe()
        cleanupSocket()
        networkMonitor.close()
        video.release()
        audioPlayer.stop()
        _state.value = ConnectionState.Idle
    }

    /// Drops the socket and everything driven by it, without touching the
    /// picture: the renderer bitmap and the decoder surface are what the user
    /// keeps looking at while the client reconnects.
    private fun cleanupSocket() {
        // Transfer ids belong to the socket's session; nothing in flight can
        // finish on the next one.
        files.onDisconnected()
        stopWatchLease()
        // Audio belongs to the socket that carried it: on the next socket a new
        // `start` follows the new welcome, and the old track must not keep
        // playing into the gap.
        audioPlayer.stop()
        _audio.value = _audio.value.copy(
            playing = false,
            available = false,
            pausedByFocus = false,
        )
        welcomeJob?.cancel()
        welcomeJob = null
        pingJob?.cancel()
        pingJob = null
        pullJob?.cancel()
        pullJob = null
        statsJob?.cancel()
        statsJob = null
        val ws = socket
        // Bump first: the cancelled socket's own callbacks must not schedule a
        // second reconnect for a session that is already being replaced.
        socketGeneration += 1
        socket = null
        ws?.cancel()
        pushMode = false
        // A new socket starts a new session: the previous session's applied
        // cell stamps mean nothing on it, and neither does its picture clock.
        synchronized(tileAppliedLock) { tileAppliedAt.clear() }
        hasImage = false
        lastClockRequestMs = 0L
        lastPictureAtMs = 0L
        // The next socket has its own path: a number measured on the old one
        // (another network, another host) must not sit in the toolbar.
        _latency.value = null
        _connectedAt.value = null
    }

    /// True when the current welcome grants input. Before a welcome (no
    /// session yet) the historical answer is "yes"; the socket is null then,
    /// so the send is a no-op either way.
    private fun inputAllowed(): Boolean {
        val caps = (_state.value as? ConnectionState.Connected)?.session?.caps
        if (caps != null && !caps.input) {
            if (!inputBlockedLogged) {
                inputBlockedLogged = true
                Log.i(TAG, "input blocked: host grants view only")
            }
            return false
        }
        return true
    }

    /// Pointer motion in picture coordinates, already normalized to [0, 1].
    /// A 「仅查看」 session sends nothing: the host would answer every event
    /// with `forbidden`, and the page already hides the controls that need
    /// input.
    fun sendMove(nx: Double, ny: Double) {
        if (!inputAllowed()) return
        val x = String.format(java.util.Locale.US, "%.5f", nx.coerceIn(0.0, 1.0))
        val y = String.format(java.util.Locale.US, "%.5f", ny.coerceIn(0.0, 1.0))
        socket?.send("""{"type":"input","k":"move","x":$x,"y":$y}""")
    }

    /// A button press needs its position in the same message: the host keeps
    /// the last move, and a press for a stale position would land elsewhere.
    fun sendPress(nx: Double, ny: Double, button: Int) {
        if (!inputAllowed()) return
        val x = String.format(java.util.Locale.US, "%.5f", nx.coerceIn(0.0, 1.0))
        val y = String.format(java.util.Locale.US, "%.5f", ny.coerceIn(0.0, 1.0))
        val events = JSONArray()
            .put(JSONObject().put("k", "move").put("x", x.toDouble()).put("y", y.toDouble()))
            .put(JSONObject().put("k", "button").put("button", button).put("down", true))
        socket?.send(JSONObject().put("type", "input").put("events", events).toString())
    }

    fun sendRelease(button: Int) {
        if (!inputAllowed()) return
        val ok = socket?.send("""{"type":"input","k":"button","button":$button,"down":false}""")
        Log.i("MolinkInput", "release button=$button sent=$ok")
    }

    /// Two-finger scroll, in whole wheel notches. Same wire event the web
    /// client sends (`k: "wheel"`, positive dx/dy = right/down); the host
    /// keeps the fractional part itself, so one notch is one notch and a
    /// slow drag does not turn into a burst of full-speed wheel steps.
    fun sendWheel(dx: Int, dy: Int) {
        if (dx == 0 && dy == 0) return
        if (!inputAllowed()) return
        val sent = socket?.send("""{"type":"input","k":"wheel","dx":$dx,"dy":$dy}""")
        Log.i("MolinkInput", "wheel dx=$dx dy=$dy sent=$sent")
    }

    /// Text committed by the IME, sent as `k: "text"` so the host receives the
    /// characters the layout produced rather than key positions (a phone
    /// keyboard has no physical codes). The protocol caps one text event at
    /// 4096 UTF-8 bytes; longer commits split on code-point boundaries, and
    /// every chunk stays under the 64-event per-message limit.
    fun sendText(text: String) {
        if (text.isEmpty() || !inputAllowed()) return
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
        if (!inputAllowed()) return
        val event = JSONObject().put("k", "key").put("code", code).put("down", down)
        val sent = socket?.send(event.put("type", "input").toString())
        Log.i("MolinkInput", "key $code down=$down sent=$sent")
    }

    /// A key-strip chord in one `input` message: pressing the modifiers and
    /// the key in separate messages would let the host inject the key between
    /// two socket writes, and a lost modifier-up would leave Ctrl stuck for
    /// every later keystroke. See `chordEvents` for the order.
    fun sendChord(modifiers: List<String>, code: String) {
        val sent = sendKeyBatch(modifiers, code)
        Log.i("MolinkInput", "chord ${modifiers.joinToString("+")}+$code sent=$sent")
    }

    /// One press from a physical (Bluetooth/OTG) keyboard. It travels as the
    /// same batch the key strip sends -- the phone's real modifiers around the
    /// key -- so a shortcut is one `input` message and no modifier can be left
    /// down on the host. The matching up event is consumed by the caller
    /// because the press already carried both edges.
    fun sendHardwareKey(event: android.view.KeyEvent): Boolean {
        val code = HardwareKeys.domCode(event.keyCode)
        if (code == null) return false
        if (event.action == android.view.KeyEvent.ACTION_UP) return true
        if (event.action != android.view.KeyEvent.ACTION_DOWN) return false
        // A view-only session has no keyboard target: swallow the press
        // rather than let it fall through to Compose focus handling.
        if (!inputAllowed()) return true
        val modifiers = HardwareKeys.modifiers(event.metaState)
        val sent = sendKeyBatch(modifiers, code)
        Log.i(
            "MolinkInput",
            "hardware key $code" +
                (if (modifiers.isEmpty()) "" else " +" + modifiers.joinToString("+")) +
                " sent=$sent",
        )
        return true
    }

    private fun sendKeyBatch(modifiers: List<String>, code: String): Boolean {
        if (!inputAllowed()) return false
        val events = JSONArray()
        for ((chordCode, down) in chordEvents(modifiers, code)) {
            events.put(JSONObject().put("k", "key").put("code", chordCode).put("down", down))
        }
        return socket?.send(JSONObject().put("type", "input").put("events", events).toString()) == true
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
        val now = SystemClock.elapsedRealtime()
        // The repair clock starts at this ask, not at the last picture the page
        // showed before it was hidden: a host that takes a moment to answer
        // must not get a second keyframe request half a second later.
        lastRepairAskMs = now
        // A new surface on the tile path needs the same fresh chain: the wait
        // is measured from here so the log names the surface, not a stale
        // preset acknowledgement from before the page was hidden.
        if (!streamPath && (renderer.paintedFrames > 0 || video.decodedFrames.get() > 0)) {
            streamWaitSinceMs = now
            streamWaitPreset = "surface"
        }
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

    /// One connection attempt: refresh the loopback session token (it is
    /// minted per session) and open the socket. Retries land here too, so a
    /// host that restarted is reached with fresh credentials.
    private suspend fun attemptConnect() {
        // The home page accepts either an address or a directory device ID. An
        // ID has no DNS meaning, so it is resolved to today's address first;
        // every retry resolves again, because a host behind a home network
        // changes address when its router does.
        var endpoint: Pair<String, Int>? = null
        if (DeviceId.looksLikeId(address)) {
            val id = DeviceId.normalize(address)
            if (id == null) {
                _state.value = ConnectionState.Failed(
                    "设备 ID 格式不正确，应为 9 位字母数字，例如 F2W-KSE-44Y。",
                    kind = FailureKind.BadAddress,
                )
                return
            }
            if (attempt == 0) {
                _state.value = ConnectionState.Connecting("正在查询设备 ${DeviceId.display(id)}…")
            }
            when (val found = directory.resolve(id)) {
                is DirectoryResult.Found -> {
                    Log.i(TAG, "directory ${DeviceId.display(id)} -> ${found.host}:${found.port}")
                    endpoint = found.host to found.port
                }
                is DirectoryResult.Failed -> {
                    // A directory answer is not a host answer: retrying the
                    // socket cannot fix "device offline", while a dropped
                    // lookup or an unreachable server is worth the normal
                    // backoff (and is retried at once when the network
                    // returns, because the card is in Reconnecting then).
                    if (found.retryable) scheduleReconnect(found.message)
                    else _state.value = ConnectionState.Failed(
                        found.message,
                        kind = FailureKind.Directory,
                    )
                    return
                }
            }
        } else {
            endpoint = MolinkAddress.parse(address)
        }
        if (endpoint == null) {
            _state.value = ConnectionState.Failed(
                "地址格式不正确，请填写主机地址（例如 192.168.1.10:28418）或 9 位设备 ID。",
                kind = FailureKind.BadAddress,
            )
            return
        }
        val (host, port) = endpoint
        lastHost = host
        lastPort = port
        // A typed verification code is a complete credential, so it is the only
        // thing sent when the user provided one. Without it the client asks the
        // host for its loopback session token -- which a phone off the host's
        // own machine cannot get, and which the host may refuse outright.
        var device: DeviceInfo? = null
        if (code.isBlank()) {
            val probe = runCatching { fetchDevice(host, port) }
            val failure = probe.exceptionOrNull()
            // Say *why* the probe failed instead of only "unreachable": the
            // core closes a plain HTTP request from a non-local client without
            // answering at all ("unexpected end of stream"), which is a
            // credential question, not an offline host.
            failure?.let {
                Log.w(TAG, "device probe failed: ${it.javaClass.simpleName}: ${it.message}")
            }
            device = probe.getOrNull()
            if (device?.token.isNullOrEmpty()) {
                // A refused HTTP answer (403/423) or a closed socket means the
                // host is up but will not hand out a token to this client;
                // asking again cannot help. Any other transport failure means
                // it did not answer at all, which is worth two quick retries
                // on a first connect (a host still booting, a link that just
                // came up) before saying so.
                val reason = failure?.message.orEmpty()
                // The host answered and named the reason: `remote_access_disabled`
                // means its LAN switch is off, which no code can fix -- the
                // remote socket is closed at accept time. Say that instead of
                // sending the user to a code box that is guaranteed to fail.
                if (HostRefusal.isAccessDisabled(reason)) {
                    _state.value = ConnectionState.Failed(
                        HostRefusal.accessDisabledCopy(),
                        kind = FailureKind.AccessDenied,
                    )
                    return
                }
                // The host closed the socket without answering: its access hook
                // dropped this machine before HTTP. That is a policy answer, so
                // neither a retry nor a verification code can get past it; the
                // way on is the host's own security switch.
                if (HostRefusal.isClosedByHost(reason)) {
                    _state.value = ConnectionState.Failed(
                        HostRefusal.refusedCopy(),
                        kind = FailureKind.AccessDenied,
                    )
                    return
                }
                val refused = reason.startsWith("device http")
                if (!refused && attempt == 0 && probeAttempts < MAX_PROBE_ATTEMPTS) {
                    probeAttempts += 1
                    val waitMs = 500L * probeAttempts
                    _state.value = ConnectionState.Connecting("正在连接 $host:$port…")
                    reconnectJob?.cancel()
                    reconnectJob = scope.launch {
                        delay(waitMs)
                        if (!closed) attemptConnect()
                    }
                    return
                }
                if (attempt > 0) {
                    scheduleReconnect(if (refused) "仍无法获取连接凭据" else "仍连不上主机")
                } else {
                    _state.value = ConnectionState.Failed(
                        if (refused) {
                            "这台主机不接受本机自动获取连接凭据，请输入主机屏幕上显示的验证码。"
                        } else {
                            HostRefusal.unreachableCopy()
                        },
                        // A credential refusal has a way on: the code box on
                        // this page, not another blind retry.
                        needsCode = refused,
                        kind = if (refused) FailureKind.Unknown else FailureKind.Offline,
                    )
                }
                return
            }
        }
        probeAttempts = 0
        if (attempt > 0) {
            _state.value = ConnectionState.Connecting("正在重新连接 ${host}:${port}（第 ${attempt} 次）…")
        } else {
            _state.value = ConnectionState.Connecting("正在连接 ${host}:${port}…")
        }
        openSocket(host, port, device?.token.orEmpty(), device?.deviceName.orEmpty())
    }

    /// A drop is not an error screen: wait a little (longer each time the host
    /// stays away) and try again, capped so a phone left on a dead host does
    /// not burn radio indefinitely. The picture on screen is untouched.
    private fun scheduleReconnect(reason: String) {
        if (closed || fatal) return
        cleanupSocket()
        attempt += 1
        if (attempt > MAX_RECONNECT_ATTEMPTS) {
            _state.value = ConnectionState.Failed(
                "多次重新连接仍未成功，请确认主机在线后重试。",
                kind = FailureKind.Offline,
            )
            return
        }
        val waitMs = backoffMs(attempt)
        Log.i(TAG, "reconnect #$attempt in ${waitMs}ms: $reason")
        _state.value = ConnectionState.Reconnecting(attempt, reason)
        reconnectJob?.cancel()
        reconnectJob = scope.launch {
            delay(waitMs)
            if (closed) return@launch
            attemptConnect()
        }
    }

    /// 0.5 s, 1 s, 2 s, 4 s, then one attempt every 8 s. A host that is merely
    /// restarting is usually back within the first two steps.
    private fun backoffMs(attempt: Int): Long = when (attempt) {
        1 -> 500L
        2 -> 1_000L
        3 -> 2_000L
        4 -> 4_000L
        else -> 8_000L
    }

    /// A failed card is not necessarily a dead host: the phone's link can stay
    /// exactly as it was while the router in between reboots or the host
    /// finishes restarting. Re-dialling on a fixed clock would spend a full
    /// reconnect (and its three probes) on a host that is still down, so the
    /// cheap test comes first: one bare TCP connect to the address of the last
    /// attempt. Only a connection that succeeds wakes the session up. The gap
    /// grows (15 s → 4 min) and the budget ends after five probes, which
    /// covers the usual "came back within a couple of minutes" case without
    /// leaving the radio busy all night.
    private fun startRecoveryProbe() {
        if (closed) return
        if (recoveryJob?.isActive == true) return
        recoveryJob = scope.launch {
            var probes = 0
            while (!closed) {
                val wait = RecoveryProbe.intervalMs(probes)
                _recovery.value = RecoveryStatus(
                    running = true,
                    probes = probes,
                    nextAtMs = SystemClock.elapsedRealtime() + wait,
                )
                delay(wait)
                when (RecoveryProbe.step(_state.value, networkMonitor.kind.value)) {
                    RecoveryProbe.Step.Stop -> {
                        _recovery.value = RecoveryStatus()
                        return@launch
                    }
                    RecoveryProbe.Step.Wait -> continue
                    RecoveryProbe.Step.Probe -> Unit
                }
                val host = lastHost ?: run {
                    _recovery.value = RecoveryStatus()
                    return@launch
                }
                val port = lastPort
                if (port <= 0) {
                    _recovery.value = RecoveryStatus()
                    return@launch
                }
                // A host dialled by device ID can come back at a different
                // address (its router hands out a new one on reboot). Ask the
                // directory again before knocking, or the probe keeps dialling
                // the address the host had before it went down and the card
                // never recovers even though the host is back.
                val endpoint = resolveProbeEndpoint(host, port)
                probes += 1
                val reachable = probeTcp(endpoint.first, endpoint.second)
                Log.i(TAG, "recovery probe #$probes ${endpoint.first}:${endpoint.second} reachable=$reachable")
                if (reachable) {
                    _recovery.value = RecoveryStatus()
                    retryNow()
                    return@launch
                }
                if (probes >= RecoveryProbe.MAX_PROBES) {
                    Log.i(TAG, "recovery probe budget spent; waiting for a person or a link change")
                    _recovery.value = RecoveryStatus(probes = probes, spent = true)
                    return@launch
                }
            }
        }
    }

    /// The address to probe. A plain address is used as it is; a device ID is
    /// looked up again, because the whole point of the directory is that the
    /// host's address can change while the ID stays. A lookup that fails or
    /// answers "not found" keeps the last known address: the directory may
    /// itself be behind the link that is down, and the probe is cheaper than
    /// a reconnect anyway.
    private suspend fun resolveProbeEndpoint(host: String, port: Int): Pair<String, Int> {
        if (!DeviceId.looksLikeId(address)) return host to port
        val id = DeviceId.normalize(address) ?: return host to port
        return when (val found = directory.resolve(id)) {
            is DirectoryResult.Found -> {
                if (found.host != host || found.port != port) {
                    Log.i(TAG, "recovery probe re-resolved ${DeviceId.display(id)} -> ${found.host}:${found.port} (was $host:$port)")
                }
                lastHost = found.host
                lastPort = found.port
                found.host to found.port
            }
            is DirectoryResult.Failed -> {
                Log.i(TAG, "recovery probe keeps $host:$port (directory: ${found.message})")
                host to port
            }
        }
    }

    private fun stopRecoveryProbe() {
        recoveryJob?.cancel()
        recoveryJob = null
        _recovery.value = RecoveryStatus()
    }

    private suspend fun probeTcp(host: String, port: Int): Boolean =
        withContext(Dispatchers.IO) {
            runCatching {
                Socket().use { socket ->
                    socket.connect(InetSocketAddress(host, port), RecoveryProbe.PROBE_TIMEOUT_MS)
                }
                true
            }.getOrDefault(false)
        }

    private fun openSocket(host: String, port: Int, sessionToken: String, hostName: String) {
        val url = "ws://$host:$port/ws/session"
        // A host the parser let through can still be rejected by OkHttp (an
        // illegal character in an ID-shaped address). Turning that into a
        // Failed state keeps a typo from crashing the process inside the
        // connect coroutine.
        val request = runCatching { Request.Builder().url(url).build() }.getOrElse {
            _state.value = ConnectionState.Failed(
                "地址格式不正确，请填写主机地址，例如 192.168.1.10:28418",
                kind = FailureKind.BadAddress,
            )
            return
        }
        // The socket being opened is the live one from this moment: every
        // callback below checks the generation so a cancelled socket's late
        // events are dropped instead of fighting the new session.
        val generation = ++socketGeneration
        val ws = client.newWebSocket(request, object : WebSocketListener() {
            override fun onOpen(webSocket: WebSocket, response: Response) {
                if (closed || generation != socketGeneration) {
                    webSocket.close(1000, "client closed")
                    return
                }
                lastRxAt = SystemClock.elapsedRealtime()
                welcomed = false
                webSocket.send(helloJson(sessionToken))
                _state.value = ConnectionState.Connecting("已建立连接，等待主机确认…")
                welcomeJob?.cancel()
                welcomeJob = scope.launch {
                    delay(WELCOME_TIMEOUT_MS)
                    if (_state.value is ConnectionState.Connecting) {
                        scheduleReconnect("主机没有响应")
                    }
                }
            }

            override fun onMessage(webSocket: WebSocket, text: String) {
                if (generation != socketGeneration) return
                lastRxAt = SystemClock.elapsedRealtime()
                val message = runCatching { JSONObject(text) }.getOrNull() ?: return
                when (message.optString("type")) {
                    "welcome" -> {
                        welcomeJob?.cancel()
                        welcomed = true
                        inputBlockedLogged = false
                        val session = parseWelcome(message, hostName)
                        pushMode = session.pushSupported
                        // A welcome is a fresh session: no picture has been
                        // applied on this socket yet. The watermark clock
                        // starts now, so a host that never delivers a picture
                        // still gets the slow-sampling hint after 5 s.
                        hasImage = false
                        lastClockRequestMs = 0L
                        lastPictureAtMs = SystemClock.elapsedRealtime()
                        synchronized(tileAppliedLock) { tileAppliedAt.clear() }
                        // A multi-monitor host names its screens in the
                        // welcome; one screen means no picker at all.
                        _displays.value = DisplayState().merge(
                            parseDisplays(message.optJSONArray("displays")),
                            if (message.has("display_index")) message.optInt("display_index") else null,
                        )
                        // The host is back. The next drop starts its backoff
                        // from the beginning again.
                        attempt = 0
                        probeAttempts = 0
                        _connectedAt.value = SystemClock.elapsedRealtime()
                        _state.value = ConnectionState.Connected(session)
                        // The second factor is single-use and expires in 30 s,
                        // so it must not ride along on a later reconnect: the
                        // host would reject a stale number and spend one of
                        // its failed-attempt slots.
                        totp = ""
                        // A fresh socket starts with a clean clipboard notice
                        // and no file list: the host re-announces whichever
                        // one its clipboard holds, and the previous session's
                        // ids mean nothing on this connection.
                        _clipboard.value = _clipboard.value.copy(
                            notice = "",
                            noticeError = false,
                            files = emptyList(),
                        )
                        // The preset is viewer-owned and per session; a
                        // reconnect starts from the host's default, so send
                        // ours again before asking for the first picture.
                        _quality.value = _quality.value.copy(
                            network = networkMonitor.kind.value,
                            applied = null,
                        )
                        sendPreset()
                        // Audio is per session too: a reconnect may land on a
                        // host whose capture just came back, and the panel's
                        // switch state must follow this welcome, not the old one.
                        _audio.value = _audio.value.copy(
                            available = session.audio,
                            format = session.audioFormat,
                            playing = false,
                            notice = "",
                        )
                        applyAudio()
                        startPing(webSocket)
                        // A pushed viewer gets a frame per capture tick; polling
                        // as well would make the host encode every frame twice.
                        if (!pushMode) startPull(webSocket)
                        // A page that stayed open across a reconnect is still
                        // being watched; one left on the home page keeps the
                        // host's clock off until it comes back.
                        if (pushMode) {
                            sendWatching(watching)
                            if (watching) startWatchLease()
                        }
                        // The decoder has no picture yet: a keyframe is the only
                        // frame it can start from.
                        webSocket.send("""{"type":"request-keyframe"}""")
                        // A new socket starts on the tile side until a stream
                        // frame proves which route this host chose for us.
                        streamPath = false
                        startStats()
                    }
                    "pong" -> notePong(message)
                    // The captured screen changed: our own switch, another
                    // viewer's, or a monitor that was plugged in / removed.
                    "display" -> applyDisplay(message)
                    "file" -> files.onJson(message)
                    // The host announces its clipboard on connect and after
                    // every change; `clipboard` is the answer to our `get`.
                    "clipboard", "clipboard-sync" -> onClipboard(message)
                    "audio" -> onAudioMessage(message)
                    "session-preset" -> applyPresetReply(message)
                    "error" -> {
                        val code = message.optString("code")
                    // A refusal aimed at the file channel (`channel_off` when
                    // this session never negotiated `files`, a coded packet
                    // error) belongs in the file panel: reconnecting would
                    // answer it the same way, and the picture is still fine.
                    if (FileErrors.isFileCode(code) || files.isTransferring()) {
                        Log.i(TAG, "file channel error code=$code")
                        files.onSessionError(code, message.optString("message"))
                        return
                    }
                    // A clipboard refusal is a panel message, not a dead
                    // link: retrying the socket would not grant the
                    // capability, and the picture is still fine.
                        if (code in CLIPBOARD_ERROR_CODES ||
                            (code == "forbidden" &&
                                SystemClock.elapsedRealtime() - lastClipboardOpAt < CLIPBOARD_REPLY_WINDOW_MS)
                        ) {
                            noteClipboard(clipboardErrorText(code), error = true)
                            return
                        }
                        if (code == "audio_unavailable" || code == "audio_failed") {
                            // Per-feature refusal: the picture is fine, the host
                            // just has no audio source (or could not open it).
                            audioPlayer.stop()
                            _audio.value = _audio.value.copy(
                                playing = false,
                                notice = if (code == "audio_unavailable") {
                                    "主机上没有可用的声音采集。"
                                } else {
                                    "主机无法开始发送声音。"
                                },
                            )
                            return
                        }
                        // A rejected preset is a picker problem, not a dead
                        // session: show it in the panel and keep the picture.
                        if (code == "bad_preset") {
                            _quality.value = _quality.value.copy(
                                error = message.optString("message").ifBlank {
                                    "主机不接受这个画质设置。"
                                },
                            )
                            return
                        }
                        // A capability refusal ("this session is not allowed
                        // to use input") is a per-feature answer, not a dead
                        // link: the picture is still fine and reconnecting
                        // would grant nothing. The controls are hidden from
                        // welcome.capabilities, so this is only reachable if
                        // the host narrowed the session after it started.
                        if (code == "forbidden") {
                            Log.i(TAG, "host refused: ${message.optString("message")}")
                            return
                        }
                        val reason = friendlyError(code, message.optString("message"))
                        if (isFatalError(code)) {
                            // The credentials or the host's policy are what
                            // failed; another attempt would ask the same
                            // question, so show it and stop. A credential
                            // refusal still has a way forward: the code the
                            // host shows on its own screen, or the six digits
                            // from the authenticator app.
                            fatal = true
                            cleanupSocket()
                            // A rejected one-time code is useless the next
                            // time; drop it so a plain retry asks the host
                            // again instead of replaying an expired number.
                            if (code == "invalid_totp") totp = ""
                            _state.value = ConnectionState.Failed(
                                reason,
                                needsCode = isCredentialError(code),
                                needsTotp = code == "totp_required" || code == "invalid_totp",
                                kind = FailureKind.HostRefused,
                            )
                        } else {
                            scheduleReconnect(reason)
                        }
                    }
                }
            }

            override fun onMessage(webSocket: WebSocket, bytes: ByteString) {
                if (generation != socketGeneration) return
                lastRxAt = SystemClock.elapsedRealtime()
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
                    Molk.TYPE_TILE_CLOCK -> handleTileClock(packet)
                    Molk.TYPE_FILE_DATA -> handleFileData(packet)
                    Molk.TYPE_AUDIO -> handleAudio(packet)
                    Molk.TYPE_CLIPBOARD_FILE -> handleClipboardFile(packet)
                    else -> Unit
                }
            }

            override fun onFailure(webSocket: WebSocket, t: Throwable, response: Response?) {
                if (closed || generation != socketGeneration) return
                Log.i(TAG, "socket failed: ${t.message} http=${response?.code}", t)
                if (response != null && (response.code == 401 || response.code == 403)) {
                    fatal = true
                    cleanupSocket()
                    _state.value = ConnectionState.Failed(
                        "主机拒绝了连接（HTTP ${response.code}），请确认地址，并输入主机上显示的验证码。",
                        needsCode = true,
                        kind = FailureKind.HostRefused,
                    )
                } else {
                    // Before `welcome` the socket has no session yet. A host
                    // with LAN access off closes it at accept time, which looks
                    // exactly like a flaky link; ask `/api/device` once on the
                    // first attempt to see whether the door is shut by policy.
                    val endpoint = MolinkAddress.parse(address)
                    if (!welcomed && attempt == 0 && endpoint != null) {
                        val (probeHost, probePort) = endpoint
                        scope.launch {
                            val hint = runCatching {
                                fetchDevice(probeHost, probePort, DEVICE_HINT_TIMEOUT_MS)
                            }.exceptionOrNull()
                            if (closed || generation != socketGeneration) return@launch
                            if (hint != null && HostRefusal.isAccessDisabled(hint.message.orEmpty())) {
                                Log.i(TAG, "socket closed before welcome: ${HostRefusal.ACCESS_DISABLED}")
                                fatal = true
                                cleanupSocket()
                                _state.value = ConnectionState.Failed(
                                    HostRefusal.accessDisabledCopy(),
                                    kind = FailureKind.AccessDenied,
                                )
                            } else if (hint != null &&
                                HostRefusal.isClosedByHost(hint.message.orEmpty())
                            ) {
                                // The host closes `/api/device` the same way it
                                // closed the socket: its access hook refuses
                                // this machine, so a code or a retry is useless.
                                Log.i(TAG, "socket closed before welcome: access refused")
                                fatal = true
                                cleanupSocket()
                                _state.value = ConnectionState.Failed(
                                    HostRefusal.refusedCopy(),
                                    kind = FailureKind.AccessDenied,
                                )
                            } else {
                                scheduleReconnect(
                                    if (response != null) "主机拒绝了连接（HTTP ${response.code}）"
                                    else "连接中断",
                                )
                            }
                        }
                        return
                    }
                    scheduleReconnect(
                        if (response != null) "主机拒绝了连接（HTTP ${response.code}）"
                        else "连接中断",
                    )
                }
            }

            override fun onClosed(webSocket: WebSocket, code: Int, reason: String) {
                if (closed || generation != socketGeneration) return
                Log.i(TAG, "socket closed: $code $reason")
                scheduleReconnect(if (reason.isBlank()) "连接中断" else "连接中断：$reason")
            }
        })
        socket = ws
    }

    /// One PCM chunk from the host. The writer thread inside `SessionAudio`
    /// does the blocking device write, so the socket reader is never stalled by
    /// a slow audio device.
    private fun handleAudio(packet: MolkPacket) {
        if (!_audio.value.playing) return
        val resume = (packet.flags and Molk.PACKET_FLAG_AUDIO_RESUME) != 0
        audioPlayer.feed(packet.payload, resume)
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
            if (streamWaitSinceMs != 0L && frame.tiles.isNotEmpty()) {
                val waited = SystemClock.elapsedRealtime() - streamWaitSinceMs
                Log.i(TAG, "stream picture back after ${waited}ms (from $streamWaitPreset)")
                streamWaitSinceMs = 0L
            }
            streamPath = true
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
        streamPath = false
        // A tile frame after a stream plan means the host stayed on the tile
        // path; the marker would otherwise blame a later stream frame.
        streamWaitSinceMs = 0L
        if (applied) {
            val now = SystemClock.elapsedRealtime()
            hasImage = true
            lastPictureAtMs = now
            synchronized(tileAppliedLock) {
                for (tile in frame.tiles) {
                    TileClockRepair.noteApplied(
                        tileAppliedAt, tile.x, tile.y, tile.w, tile.h, packet.tsUs,
                    )
                }
            }
        }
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

    /// The host's per-cell freshness map (`tile_clock`, 0x15). Cells whose
    /// newest pixels are more than a second newer than what this client
    /// applied were missed on the wire: merge the stale cells into optimal
    /// rectangles and ask for them by name with one `request-tiles` message.
    /// The host answers with an ordinary tile refresh (a dirty-block patch),
    /// never a keyframe, so a static screen with nothing stale sends nothing
    /// and a lost refresh repairs itself on the next clock tick.
    private fun handleTileClock(packet: MolkPacket) {
        val clock = TileClockRepair.parse(packet.payload) ?: return
        // Before the first picture the tile path has nothing to repair yet;
        // the session's initial keyframe/frame request covers that.
        if (!hasImage) return
        val now = SystemClock.elapsedRealtime()
        if (now - lastClockRequestMs < TileClockRepair.CLOCK_REQUEST_GAP_MS) return
        val rects = synchronized(tileAppliedLock) {
            TileClockRepair.staleRects(clock, tileAppliedAt)
        }
        if (rects.isEmpty()) return
        lastClockRequestMs = now
        val tiles = JSONArray()
        for (rect in rects) {
            tiles.put(
                JSONObject()
                    .put("x", rect.x)
                    .put("y", rect.y)
                    .put("w", rect.w)
                    .put("h", rect.h),
            )
        }
        val message = JSONObject().put("type", "request-tiles").put("tiles", tiles)
        val sent = socket?.send(message.toString()) == true
        Log.i(TAG, "tile-clock -> request-tiles rects=${rects.size} sent=$sent")
    }

    /// `file_data`: u32 transfer id, u32 reserved, u64 offset, then bytes.
    private fun handleFileData(packet: MolkPacket) {
        val payload = packet.payload
        if (payload.size < 16) return
        val view = java.nio.ByteBuffer.wrap(payload).order(java.nio.ByteOrder.LITTLE_ENDIAN)
        val id = view.getInt(0)
        val offset = view.getLong(8)
        val data = ByteArray(payload.size - 16)
        System.arraycopy(payload, 16, data, 0, data.size)
        files.onChunk(id, offset, data)
    }

    /// `clipboard_file`: u32 file id, u32 status, u64 offset, then the bytes of
    /// one requested range. The transfer queue owns the file on disk; this only
    /// hands the range over.
    private fun handleClipboardFile(packet: MolkPacket) {
        val payload = packet.payload
        if (payload.size < 16) return
        val view = java.nio.ByteBuffer.wrap(payload).order(java.nio.ByteOrder.LITTLE_ENDIAN)
        val id = view.getInt(0)
        val status = view.getInt(4)
        val offset = view.getLong(8)
        val data = payload.copyOfRange(16, payload.size)
        files.onClipboardChunk(id, status, offset, data)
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
            var lastStreamPainted = video.decodedFrames.get()
            while (!closed) {
                delay(1000)
                val bytes = bytesSinceStats
                val frames = framesSinceStats
                bytesSinceStats = 0
                framesSinceStats = 0
                val streamPainted = video.decodedFrames.get()
                val streamFps = (streamPainted - lastStreamPainted).coerceAtLeast(0L).toInt()
                if (streamPainted > lastStreamPainted) {
                    hasImage = true
                    lastPictureAtMs = android.os.SystemClock.elapsedRealtime()
                }
                lastStreamPainted = streamPainted
                val painted = renderer.paintedFrames + streamPainted
                // Time spent on the home page, in another app or behind the
                // lock screen is not a stall: the host was told to stop pushing,
                // so counting those seconds would make every return look like a
                // frozen picture and pop the repair banner at once.
                idlePaintSeconds = StreamRepair.idleSeconds(
                    watching = watching,
                    painted = painted,
                    sinceStats = paintedSinceStats,
                    previous = idlePaintSeconds,
                )
                paintedSinceStats = painted
                // A decoder that stopped producing frames is not a dead
                // socket: the host may still be answering pings while its
                // capture sits behind a secure desktop or restarts its
                // encoder. Ask for a keyframe now and then so the picture
                // comes back on its own, and stop after a bounded budget so a
                // host that truly has no picture is not polled forever.
                val stalled = StreamRepair.stalled(streamPath, streamPainted, idlePaintSeconds)
                if (!stalled) repairAsks = 0
                val now = android.os.SystemClock.elapsedRealtime()
                val repairing = StreamRepair.shouldAsk(
                    connected = _state.value is ConnectionState.Connected,
                    watching = watching,
                    stalled = stalled,
                    sinceAskMs = now - lastRepairAskMs,
                    asks = repairAsks,
                )
                if (repairing) {
                    repairAsks += 1
                    lastRepairAskMs = now
                    Log.i(TAG, "picture stalled ${idlePaintSeconds}s, request-keyframe #$repairAsks")
                    requestKeyframe()
                }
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
                    codec = if (streamPath) video.lastCodec.ifEmpty { renderer.lastCodec }
                    else renderer.lastCodec.ifEmpty { video.lastCodec },
                    decodeError = video.lastError,
                    streamPainted = streamPainted,
                    streamFps = streamFps,
                    streamLive = streamPath,
                    latencyMs = _latency.value,
                    repairing = stalled && repairAsks in 1 until StreamRepair.MAX_ASKS,
                )
                // The host's bitrate/QoS uses this to tell "the client is the
                // limit" from "the link is". A viewer that never reports looks
                // stuck at 0 fps and gets squeezed for no reason. The round
                // trip is its own measurement, not a constant: a phone on a
                // cellular link must not look like a loopback viewer.
                socket?.send(
                    """{"type":"viewer","fps":$frames,"dropped":0,"rx":$bytes,"rtt":${_latency.value ?: 0}}""",
                )
            }
        }
    }

    /// A `pong` carries back the `t` we stamped on the `ping`; the difference is
    /// the round trip. The host answers from the same socket, so this includes
    /// its processing but nothing else, which is what a user feels.
    private fun notePong(message: JSONObject) {
        val sample = rttFromEcho(message.optLong("t", 0L), System.currentTimeMillis()) ?: return
        _latency.value = smoothRtt(_latency.value, sample)
        Log.d(TAG, "rtt ${sample}ms (smoothed ${_latency.value}ms)")
    }

    /// Periodic `ping` keeps NAT mappings alive and notices a dead host; the
    /// host answers `pong` from the same socket. A phone that changed networks
    /// leaves a socket that still looks open, so silence -- not a close event
    /// -- is the signal that the session is gone.
    private fun startPing(ws: WebSocket) {
        pingJob?.cancel()
        pingJob = scope.launch {
            while (!closed) {
                delay(PING_INTERVAL_MS)
                if (SystemClock.elapsedRealtime() - lastRxAt > SILENCE_TIMEOUT_MS) {
                    Log.w(TAG, "silent for ${SystemClock.elapsedRealtime() - lastRxAt}ms")
                    scheduleReconnect("主机长时间没有响应")
                    return@launch
                }
                val payload = JSONObject().put("type", "ping").put("t", System.currentTimeMillis())
                if (!ws.send(payload.toString())) {
                    scheduleReconnect("连接中断")
                    return@launch
                }
            }
        }
    }

    private fun helloJson(sessionToken: String): String {
        // 视频解码 off: do not advertise a stream the user does not want; the
        // host then keeps this viewer on the tile path. `video_push` stays on
        // either way -- it is the host's frame clock, and it drives tile
        // frames too (the client pulls only when the host says push is off).
        val stream = settings.streamDecode()
        // AV1 halves the bitrate on hosts that can produce it, but only a
        // device with an AV1 decoder may claim it: the host picks the primary
        // codec from what the viewers advertise.
        val av1 = DecoderSupport.advertisesAv1(stream, DecoderSupport.av1)
        val hello = JSONObject()
            .put("type", "hello")
            .put("token", code.trim())
            .put("intent", "desktop")
            .put("seq_clock", true)
            .put("tile_deflate", true)
            .put("video_push", true)
            .put("av1_stream", av1)
            .put("h264_stream", stream)
            .put("vp9_stream", stream)
            .put("vp8_stream", stream)
            .put("av1_native", false)
            .put("clipboard_stream", true)
            .put("clipboard_pull", true)
            .put("webrtc", false)
            .put("name", clientName)
            .put("client", "molink-android")
            .put("protocol", 1)
        if (sessionToken.isNotEmpty()) hello.put("session", sessionToken)
        // Only present after the host asked for it; the host spends the
        // verification code only once both factors pass, so a stale set of six
        // digits never burns the code budget.
        if (totp.isNotEmpty()) hello.put("totp", totp)
        Log.i(TAG, "hello stream=$stream av1=$av1 push=true totp=${totp.isNotEmpty()}")
        return hello.toString()
    }

    private fun fetchDevice(host: String, port: Int, timeoutMs: Long = DEVICE_TIMEOUT_MS): DeviceInfo {
        val builder = Request.Builder().url("http://$host:$port/api/device")
        // `10.0.2.2` is the emulator's alias for the development machine's
        // loopback; the core only serves device credentials when the Host
        // header names loopback as well, so say where the request really goes.
        if (host == "10.0.2.2") builder.header("Host", "127.0.0.1:$port")
        val http = client.newBuilder().readTimeout(timeoutMs, TimeUnit.MILLISECONDS)
            .callTimeout(timeoutMs, TimeUnit.MILLISECONDS).build()
        http.newCall(builder.build()).execute().use { response ->
            if (!response.isSuccessful) {
                // The body names the refusal: `remote_access_disabled` means the
                // host is up but serves only itself, `unauthorized` means it
                // wants a code. Same status family, different way out.
                val wireCode = runCatching {
                    JSONObject(response.body?.string().orEmpty()).optString("code")
                }.getOrDefault("")
                Log.w(TAG, "device fetch failed: HTTP ${response.code} code=$wireCode")
                error("device http ${response.code} $wireCode".trim())
            }
            val body = JSONObject(response.body?.string().orEmpty())
            return DeviceInfo(
                token = body.optString("token"),
                deviceName = body.optString("device_name"),
                version = body.optString("version"),
            )
        }
    }

    /// A `display` message: `index` names the screen now captured, `displays`
    /// is resent when the monitor list itself changed. Both fields are
    /// optional, so `merge` keeps whatever the message leaves out.
    private fun applyDisplay(message: JSONObject) {
        val before = _displays.value
        val after = before.merge(
            message.optJSONArray("displays")?.let { parseDisplays(it) },
            if (message.has("index")) message.optInt("index") else null,
        )
        _displays.value = after
        if (after.current != before.current || after.displays != before.displays) {
            Log.i(
                TAG,
                "display now ${after.currentDisplay()?.label() ?: after.current} " +
                    "of ${after.displays.size}",
            )
        }
        // Frames carry the new size, but the placeholder rectangle and the
        // status line read the session; keep it honest before the first frame
        // of the new screen lands.
        val shown = after.currentDisplay() ?: return
        if (shown.width <= 0 || shown.height <= 0) return
        val state = _state.value
        if (state is ConnectionState.Connected) {
            val session = state.session
            if (session.screenWidth != shown.width || session.screenHeight != shown.height) {
                _state.value = ConnectionState.Connected(
                    session.copy(screenWidth = shown.width, screenHeight = shown.height),
                )
            }
        }
    }

    private fun parseDisplays(array: JSONArray?): List<HostDisplay> {
        if (array == null) return emptyList()
        val list = mutableListOf<HostDisplay>()
        for (i in 0 until array.length()) {
            val item = array.optJSONObject(i) ?: continue
            list.add(
                HostDisplay(
                    index = item.optInt("index", i),
                    name = item.optString("name"),
                    x = item.optInt("x"),
                    y = item.optInt("y"),
                    width = item.optInt("width"),
                    height = item.optInt("height"),
                    primary = item.optBoolean("primary"),
                ),
            )
        }
        return list
    }

    private fun parseWelcome(message: JSONObject, hostName: String): HostSession {
        val tiles = message.optJSONObject("tiles") ?: JSONObject()
        val codecs = mutableListOf<String>()
        message.optJSONArray("stream_codecs")?.let { array ->
            for (i in 0 until array.length()) codecs.add(array.optString(i))
        }
        val caps = parseCaps(message)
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
            clipboardSupported = message.optBoolean("clipboard", false),
            clipboardPull = message.optBoolean("clipboard_pull", false),
            audio = message.optBoolean("audio", false),
            audioFormat = parseAudioFormat(message.optJSONObject("audio_format")),
            caps = caps,
        )
    }

    /// Reads `welcome.capabilities` and folds in the older summary flags.
    /// A core from before the object answered only `input` / `files` /
    /// `clipboard` / `audio`; those same fields still ride along, so an
    /// absent key falls back to them rather than to a made-up `true`.
    private fun parseCaps(message: JSONObject): SessionCaps {
        val values = mutableMapOf<String, Boolean>()
        message.optJSONObject("capabilities")?.let { caps ->
            val keys = caps.keys()
            while (keys.hasNext()) {
                val key = keys.next()
                values[key] = caps.optBoolean(key, true)
            }
        }
        val files = message.optBoolean("files", true)
        val clipboard = message.optBoolean("clipboard", false)
        values["input"] = values["input"] ?: message.optBoolean("input", true)
        values["files_read"] = values["files_read"] ?: files
        values["files_write"] = values["files_write"] ?: files
        values["clipboard_read"] = values["clipboard_read"] ?: clipboard
        values["clipboard_write"] = values["clipboard_write"] ?: clipboard
        values["audio"] = values["audio"] ?: message.optBoolean("audio", false)
        return SessionCaps.of(values)
    }

    /// `welcome.audio_format` names the rate twice (`sample_rate` and the older
    /// `rate`); either is enough. A missing object leaves the format unknown
    /// until the `audio started` reply, which repeats it.
    private fun parseAudioFormat(format: JSONObject?): AudioSpec? {
        if (format == null) return null
        val rate = format.optInt("sample_rate", format.optInt("rate", 0))
        val channels = format.optInt("channels", 0)
        if (rate <= 0 || channels <= 0) return null
        return AudioSpec(rate, channels, format.optInt("bits", 16))
    }

    /// Errors where retrying with the same code cannot succeed.
    private fun isFatalError(code: String): Boolean = code in setOf(
        "invalid_token",
        "unauthorized",
        "host_locked",
        "locked",
        "too_many_attempts",
        "ip_banned",
        "totp_required",
        "invalid_totp",
        "access_denied",
        "host_only_mode",
    )

    /// Errors a verification code can clear. The host locks itself after an
    /// idle period and answers `host_locked`; a stale or missing code answers
    /// `invalid_token`. A policy refusal (access_denied, host_only_mode) is
    /// not one of these -- no code would help.
    private fun isCredentialError(code: String): Boolean = code in setOf(
        "invalid_token",
        "unauthorized",
        "host_locked",
        "locked",
    )

    private fun friendlyError(code: String, detail: String): String = when (code) {
        "invalid_token" -> "验证码不正确，请输入主机屏幕上显示的验证码。"
        "unauthorized" -> "主机拒绝了这个连接，请确认地址，并输入主机上显示的验证码。"
        "host_locked" -> "主机已锁定，输入主机屏幕上显示的验证码即可解锁。"
        "locked" -> "主机已锁定，输入主机屏幕上显示的验证码即可解锁。"
        "too_many_attempts" -> "尝试次数过多，请稍后再试。"
        "ip_banned" -> "本机地址已被主机暂时禁止连接。"
        "totp_required" -> "主机开启了两步验证，请输入验证器上的 6 位动态码。"
        "invalid_totp" -> "动态码不正确或已过期，请输入验证器上当前的 6 位数字。"
        "access_denied" -> "主机用户拒绝了这次连接。"
        "host_only_mode" -> "对方只允许作为主机，不接受远程连接。"
        else -> if (detail.isNotBlank()) "连接失败：$detail" else "连接失败，请稍后重试。"
    }

    private companion object {
        const val TAG = "MolinkConnection"
        const val DEFAULT_PORT = 28418
        const val PING_INTERVAL_MS = 5_000L
        /// Renew the "this picture is being watched" lease well inside the
        /// host's 15 s window, so one slow tick never stops the stream.
        const val WATCH_LEASE_RENEW_MS = 10_000L
        const val WELCOME_TIMEOUT_MS = 8_000L
        /// A loopback `/api/device` answers in milliseconds; a host that keeps
        /// this request open has either no local token to hand out or its LAN
        /// switch off, and waiting longer only makes the first card look dead.
        const val DEVICE_TIMEOUT_MS = 6_000L
        /// The same probe used purely to explain a dropped socket, so it must
        /// not add a second long wait on top of the reconnect delay.
        const val DEVICE_HINT_TIMEOUT_MS = 2_500L
        /// Three ping intervals without a single message means the socket is a
        /// zombie (Wi-Fi to mobile handoff, host suspended); reconnect instead
        /// of waiting for a TCP timeout that can take minutes.
        const val SILENCE_TIMEOUT_MS = 15_000L
        /// Roughly two minutes of retries: long enough for a host restart or a
        /// brief network gap, short enough to stop draining the battery.
        const val MAX_RECONNECT_ATTEMPTS = 15
        /// Two extra probes on a first connect when the host did not answer at
        /// all, before the card reports it as unreachable.
        const val MAX_PROBE_ATTEMPTS = 2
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
        /// Error codes the host uses only for clipboard requests. They must
        /// not tear the session down; the panel shows them instead.
        val CLIPBOARD_ERROR_CODES = setOf(
            "not_implemented",
            "clipboard_too_large",
            "bad_clipboard",
        )
        /// A `forbidden` error inside this window after a clipboard request is
        /// that request being refused, not a failure of some other feature.
        const val CLIPBOARD_REPLY_WINDOW_MS = 5_000L
    }
}

/// Accepts `host`, `host:port`, or a full URL; the default port is the core's
/// own default 28418 so typing a bare address works. Shared with the home page: a typo
/// must be refused before a session exists, not after OkHttp throws inside the
/// connect coroutine.
object MolinkAddress {
    private const val DEFAULT_PORT = 28418

    fun parse(value: String): Pair<String, Int>? {
        var text = value.trim()
            .removePrefix("ws://").removePrefix("wss://")
            .removePrefix("http://").removePrefix("https://")
            .trimEnd('/')
        if (text.isEmpty()) return null
        // Drop any path the user pasted along with the address.
        text = text.substringBefore('/')
        var host = text
        var port = DEFAULT_PORT
        val bracketed = text.startsWith("[")
        if (bracketed) {
            val end = text.indexOf(']')
            if (end < 0) return null
            host = text.substring(1, end)
            val rest = text.substring(end + 1)
            if (rest.startsWith(":")) port = rest.drop(1).toIntOrNull() ?: return null
        } else if (text.count { it == ':' } == 1) {
            host = text.substringBefore(':')
            port = text.substringAfter(':').toIntOrNull() ?: return null
        } else if (text.count { it == ':' } > 1) {
            // More than one colon without brackets is a doubled address
            // ("10.0.2.2:2841810.0.2.2:28418"), not a host.
            return null
        }
        if (host.isBlank() || port !in 1..65535) return null
        if (!bracketed && host.any { it.isWhitespace() || it == ':' || it == '/' }) return null
        return host to port
    }
}
