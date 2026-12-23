package com.molink.app

import android.Manifest
import android.app.Activity
import android.content.ClipData
import android.content.ClipboardManager
import android.content.Context
import android.content.ContextWrapper
import android.content.Intent
import android.content.pm.PackageManager
import android.net.Uri
import android.provider.Settings
import android.graphics.RectF
import android.graphics.SurfaceTexture
import android.os.Build
import android.os.Bundle
import android.os.PowerManager
import android.os.SystemClock
import android.view.Surface
import android.view.TextureView
import android.view.WindowManager
import androidx.core.app.NotificationManagerCompat
import androidx.core.content.ContextCompat
import androidx.core.view.WindowCompat
import androidx.core.view.WindowInsetsCompat
import androidx.core.view.WindowInsetsControllerCompat
import androidx.activity.ComponentActivity
import androidx.activity.SystemBarStyle
import androidx.activity.compose.BackHandler
import androidx.activity.compose.rememberLauncherForActivityResult
import androidx.activity.compose.setContent
import androidx.activity.enableEdgeToEdge
import androidx.activity.result.contract.ActivityResultContracts
import androidx.compose.foundation.Canvas
import androidx.compose.foundation.Image
import androidx.compose.foundation.background
import androidx.compose.foundation.border
import androidx.compose.foundation.clickable
import androidx.compose.foundation.combinedClickable
import androidx.compose.foundation.horizontalScroll
import androidx.compose.foundation.rememberScrollState
import androidx.compose.foundation.shape.RoundedCornerShape
import androidx.compose.foundation.verticalScroll
import androidx.compose.foundation.gestures.awaitEachGesture
import androidx.compose.foundation.gestures.awaitFirstDown
import androidx.compose.foundation.layout.Arrangement
import androidx.compose.foundation.layout.Box
import androidx.compose.foundation.layout.BoxWithConstraints
import androidx.compose.foundation.layout.Column
import androidx.compose.foundation.layout.ColumnScope
import androidx.compose.foundation.layout.Row
import androidx.compose.foundation.layout.RowScope
import androidx.compose.foundation.layout.Spacer
import androidx.compose.foundation.layout.WindowInsets
import androidx.compose.foundation.layout.displayCutoutPadding
import androidx.compose.foundation.layout.fillMaxHeight
import androidx.compose.foundation.layout.fillMaxSize
import androidx.compose.foundation.layout.fillMaxWidth
import androidx.compose.foundation.layout.height
import androidx.compose.foundation.layout.heightIn
import androidx.compose.foundation.layout.ime
import androidx.compose.foundation.layout.imePadding
import androidx.compose.foundation.layout.navigationBarsPadding
import androidx.compose.foundation.layout.offset
import androidx.compose.foundation.layout.padding
import androidx.compose.foundation.layout.size
import androidx.compose.foundation.layout.statusBarsPadding
import androidx.compose.foundation.layout.width
import androidx.compose.foundation.text.BasicTextField
import androidx.compose.foundation.text.KeyboardActions
import androidx.compose.foundation.text.KeyboardOptions
import androidx.compose.foundation.text.selection.SelectionContainer
import androidx.compose.material.icons.Icons
import androidx.compose.material.icons.filled.ArrowBack
import androidx.compose.material.icons.filled.ArrowUpward
import androidx.compose.material.icons.filled.Check
import androidx.compose.material.icons.filled.CheckCircle
import androidx.compose.material.icons.filled.Checklist
import androidx.compose.material.icons.filled.Close
import androidx.compose.material.icons.filled.Computer
import androidx.compose.material.icons.filled.ContentPaste
import androidx.compose.material.icons.filled.CreateNewFolder
import androidx.compose.material.icons.filled.Delete
import androidx.compose.material.icons.filled.Download
import androidx.compose.material.icons.filled.Edit
import androidx.compose.material.icons.filled.Folder
import androidx.compose.material.icons.filled.InsertDriveFile
import androidx.compose.material.icons.filled.Keyboard
import androidx.compose.material.icons.filled.MoreHoriz
import androidx.compose.material.icons.filled.PlayArrow
import androidx.compose.material.icons.filled.QrCodeScanner
import androidx.compose.material.icons.filled.RadioButtonUnchecked
import androidx.compose.material.icons.filled.Refresh
import androidx.compose.material.icons.filled.Search
import androidx.compose.material.icons.filled.Settings
import androidx.compose.material.icons.filled.Star
import androidx.compose.material.icons.filled.StarBorder
import androidx.compose.material.icons.filled.Storage
import androidx.compose.material.icons.filled.Tune
import androidx.compose.material.icons.filled.UploadFile
import androidx.compose.material3.AlertDialog
import androidx.compose.material3.Button
import androidx.compose.material3.ExperimentalMaterial3Api
import androidx.compose.material3.Icon
import androidx.compose.material3.IconButton
import androidx.compose.material3.LinearProgressIndicator
import androidx.compose.material3.MaterialTheme
import androidx.compose.material3.OutlinedTextField
import androidx.compose.material3.Surface
import androidx.compose.material3.Switch
import androidx.compose.material3.Text
import androidx.compose.material3.TextButton
import androidx.compose.material3.darkColorScheme
import androidx.compose.runtime.Composable
import androidx.compose.runtime.DisposableEffect
import androidx.compose.runtime.LaunchedEffect
import androidx.compose.runtime.collectAsState
import androidx.compose.runtime.getValue
import androidx.compose.runtime.mutableIntStateOf
import androidx.compose.runtime.mutableStateListOf
import androidx.compose.runtime.mutableStateMapOf
import androidx.compose.runtime.mutableStateOf
import androidx.compose.runtime.remember
import androidx.compose.runtime.saveable.rememberSaveable
import androidx.compose.runtime.setValue
import androidx.compose.runtime.key
import androidx.compose.runtime.rememberUpdatedState
import androidx.compose.ui.viewinterop.AndroidView
import androidx.compose.ui.graphics.ImageBitmap
import androidx.compose.ui.graphics.SolidColor
import androidx.compose.ui.graphics.asImageBitmap
import androidx.compose.ui.layout.ContentScale
import androidx.compose.ui.platform.LocalConfiguration
import androidx.compose.ui.platform.LocalLifecycleOwner
import androidx.compose.ui.unit.IntOffset
import androidx.compose.ui.unit.IntSize
import androidx.lifecycle.Lifecycle
import androidx.lifecycle.LifecycleEventObserver
import com.molink.app.net.ClipboardState
import com.molink.app.net.ClipboardText
import com.molink.app.net.HostClipboardFile
import com.molink.app.transfer.clipboardTaskFor
import com.molink.app.net.AudioState
import com.molink.app.net.ConnectionState
import com.molink.app.net.DeviceId
import com.molink.app.net.DirectoryLookup
import com.molink.app.net.DirectoryTls
import com.molink.app.net.DisplayState
import com.molink.app.net.FrameStats
import com.molink.app.net.Molk
import com.molink.app.net.MolinkAddress
import com.molink.app.net.MolinkConnection
import com.molink.app.net.MouseButtons
import com.molink.app.net.MouseWheel
import com.molink.app.net.NetworkKind
import com.molink.app.net.PresetPlan
import com.molink.app.net.QualityState
import com.molink.app.net.QualityTier
import com.molink.app.net.ScanTarget
import com.molink.app.net.SessionCaps
import com.molink.app.net.TotpCode
import com.molink.app.net.latencyTier
import com.molink.app.net.formatLiveStats
import com.molink.app.net.planFor
import com.molink.app.render.AudioFocusPolicy
import com.molink.app.store.AppSettings
import com.molink.app.store.BackgroundKeep
import com.molink.app.store.DisplayMode
import com.molink.app.store.PointerMode
import com.molink.app.store.SessionBucket
import com.molink.app.store.RecoveryStatus
import com.molink.app.store.note
import com.molink.app.store.SessionFilter
import com.molink.app.store.SessionGroups
import com.molink.app.store.SessionRetry
import com.molink.app.store.switchNote
import com.molink.app.store.switchRowAddress
import com.molink.app.store.splitHostLabel
import com.molink.app.store.LastSessionStore
import com.molink.app.store.RecentHostStore
import com.molink.app.ui.HomeLayout
import com.molink.app.ui.FileChrome
import com.molink.app.ui.PanelLayout
import com.molink.app.ui.ToolbarLayout
import com.molink.app.ui.QrScannerScreen
import com.molink.app.ui.SessionBackTarget
import com.molink.app.ui.sessionBackTarget
import com.molink.app.ui.SessionFacts
import com.molink.app.ui.SessionInfoPanel
import com.molink.app.ui.ViewOnlyToggleButton
import com.molink.app.render.PictureGeometry
import com.molink.app.render.TrackpadPointer
import com.molink.app.render.SessionSnapshot
import com.molink.app.transfer.BrowseList
import com.molink.app.transfer.BrowseSelection
import com.molink.app.transfer.BrowseSort
import com.molink.app.transfer.NewFolder
import com.molink.app.transfer.RemoteEntry
import com.molink.app.transfer.TransferCardLine
import com.molink.app.transfer.TransferKind
import com.molink.app.transfer.TransferQueue
import com.molink.app.transfer.TransferRate
import com.molink.app.transfer.TransferStatus
import com.molink.app.transfer.TransferTask
import com.molink.app.transfer.UploadTarget
import androidx.compose.ui.Alignment
import androidx.compose.ui.Modifier
import androidx.compose.ui.graphics.graphicsLayer
import androidx.compose.ui.geometry.Rect
import androidx.compose.ui.geometry.Offset
import androidx.compose.ui.graphics.Color
import androidx.compose.ui.graphics.FilterQuality
import androidx.compose.ui.draw.clip
import androidx.compose.ui.draw.clipToBounds
import androidx.compose.ui.graphics.graphicsLayer
import androidx.compose.ui.hapticfeedback.HapticFeedbackType
import androidx.compose.ui.graphics.drawscope.drawIntoCanvas
import androidx.compose.ui.graphics.nativeCanvas
import androidx.compose.ui.input.key.Key
import androidx.compose.ui.input.key.KeyEvent
import androidx.compose.ui.input.key.KeyEventType
import androidx.compose.ui.input.key.key
import androidx.compose.ui.input.key.onPreviewKeyEvent
import androidx.compose.ui.input.key.type
import androidx.compose.ui.input.pointer.PointerType
import androidx.compose.ui.input.pointer.pointerInput
import androidx.compose.ui.platform.LocalContext
import androidx.compose.ui.platform.LocalDensity
import androidx.compose.ui.platform.LocalFocusManager
import androidx.compose.ui.platform.LocalHapticFeedback
import androidx.compose.ui.platform.LocalSoftwareKeyboardController
import androidx.compose.ui.focus.FocusRequester
import androidx.compose.ui.focus.focusRequester
import androidx.compose.ui.text.SpanStyle
import androidx.compose.ui.text.TextRange
import androidx.compose.ui.text.TextStyle
import androidx.compose.ui.text.buildAnnotatedString
import androidx.compose.ui.text.withStyle
import androidx.compose.ui.text.input.ImeAction
import androidx.compose.ui.text.input.KeyboardType
import androidx.compose.ui.text.input.TextFieldValue
import androidx.compose.ui.text.style.TextAlign
import androidx.compose.ui.text.style.TextOverflow
import androidx.compose.ui.unit.dp
import androidx.compose.ui.unit.sp
import java.time.Instant
import java.time.LocalDate
import java.time.ZoneId
import kotlinx.coroutines.delay
import kotlinx.coroutines.Dispatchers
import kotlinx.coroutines.launch
import kotlinx.coroutines.withContext
import kotlin.math.abs
import kotlin.math.min
import kotlin.math.roundToInt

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
    /// Where an unclaimed hardware key goes. The session page installs this
    /// while it is the visible page; the home page, dialogs and an open IME
    /// leave it empty, so local typing is unaffected. A Bluetooth or OTG
    /// keyboard otherwise reached nothing: the hidden IME field only receives
    /// keys while it holds focus (after the toolbar's keyboard button).
    ///
    /// This runs before the view hierarchy, not after it: Compose treats an
    /// arrow key with no focused field as a focus move, so a D-pad press would
    /// land focus on the hidden IME field and raise the keyboard over the
    /// remote picture instead of reaching it.
    internal var hardwareKeySink: ((android.view.KeyEvent) -> Boolean)? = null

    /// Where a physical mouse's hover, wheel and side-button events go. The
    /// session page installs this while the picture is what the user is
    /// looking at; the home page, full-screen panels and an open IME leave it
    /// empty, so scrolling a file list or a settings page stays local.
    internal var hardwarePointerSink: ((android.view.MotionEvent) -> Boolean)? = null

    override fun dispatchKeyEvent(event: android.view.KeyEvent): Boolean {
        val sink = hardwareKeySink
        if (sink != null && sink(event)) return true
        return super.dispatchKeyEvent(event)
    }

    override fun dispatchGenericMotionEvent(event: android.view.MotionEvent): Boolean {
        val sink = hardwarePointerSink
        if (sink != null && sink(event)) return true
        return super.dispatchGenericMotionEvent(event)
    }

    override fun onCreate(savedInstanceState: Bundle?) {
        super.onCreate(savedInstanceState)
        // Edge-to-edge: the picture is centred on the display (symmetric bars
        // on any notch/gesture-bar layout) and a touch maps 1:1 to the screen.
        // The toolbar and the handle pad themselves into the insets.
        // The app is always dark, so the system bars need light icons even when
        // the phone is in light mode (otherwise the clock and battery icons are
        // near-black on the dark canvas and effectively invisible).
        enableEdgeToEdge(
            statusBarStyle = SystemBarStyle.dark(android.graphics.Color.TRANSPARENT),
            navigationBarStyle = SystemBarStyle.dark(android.graphics.Color.TRANSPARENT),
        )
        // The session page owns the whole screen; the keyboard must resize it
        // rather than cover it (the toolbar stays reachable).
        window.setSoftInputMode(WindowManager.LayoutParams.SOFT_INPUT_ADJUST_RESIZE)
        openSessionFromIntent(intent)
        setContent {
            MaterialTheme(colorScheme = MolinkDark, shapes = MolinkShapes) {
                Surface(modifier = Modifier.fillMaxSize(), color = MaterialTheme.colorScheme.background) {
                    MoLinkApp()
                }
            }
        }
    }

    /// A notification row carries the host it belongs to. The activity is
    /// singleTop, so a tap while the app is on screen arrives here instead of
    /// recreating the UI (which would drop the page the user was on).
    override fun onNewIntent(intent: Intent) {
        super.onNewIntent(intent)
        setIntent(intent)
        openSessionFromIntent(intent)
    }

    private fun openSessionFromIntent(intent: Intent?) {
        android.util.Log.i(
            "MolinkNotify",
            "activity intent: ${intent?.action}/${intent?.component?.className} extras=${intent?.extras?.keySet()}",
        )
        val address = intent?.getStringExtra(EXTRA_OPEN_ADDRESS) ?: return
        android.util.Log.i("MolinkNotify", "open request from notification: $address")
        (application as? MoLinkApplication)?.requestOpen(address)
    }

    companion object {
        /// Extra on the activity intent built by a session notification row.
        const val EXTRA_OPEN_ADDRESS = "com.molink.app.OPEN_ADDRESS"
    }
}

internal data class Host(
    val address: String,
    val label: String,
    val code: String = "",
    val lastUsed: Long = 0L,
    /// Pinned to the top of the recent list. It is a property of the saved
    /// entry, so a session's Host only carries it for the home page.
    val favorite: Boolean = false,
)

/// The saved session list survives the activity being recreated (a low-memory
/// kill while the app is in the background): the task's saved state carries
/// every live host, so the phone reconnects to them instead of losing them.
/// A verification code travels only in the saved state, never to disk -- a
/// restart from scratch asks for it again.
private val SessionListSaver = androidx.compose.runtime.saveable.listSaver<List<Host>, String>(
    save = { hosts -> hosts.flatMap { listOf(it.address, it.label, it.code) } },
    restore = { fields ->
        fields.chunked(3).map { Host(it[0], it[1], it.getOrElse(2) { "" }) }
    },
)

/// Upper bound on parallel sessions: every live session owns a socket, a
/// decoder and a full-frame snapshot, so an opened-ended list would let a
/// user accidentally hold a dozen hosts (and a dozen encoders) open on a
/// phone.
private const val MAX_SESSIONS = 4

/// A session that outlives the page that shows it. The socket, the decoder
/// surface and the cached picture belong to the app, not to the session page,
/// so going back to the home screen leaves the host connection running (the
/// home page lists it as a live session) instead of hanging up.
internal class SessionRuntime(context: Context, val host: Host) {
    val connection = MolinkConnection(context = context, address = host.address, code = host.code)
    val snapshot = SessionSnapshot(context, host.address)

    /// The name shown on this session's card and toolbar. Renaming is a local
    /// convenience -- the host knows nothing about it -- so it lives here (and
    /// in the recent-host list) rather than in the saved `host` entry, and it
    /// changes without touching the socket.
    var label by mutableStateOf(host.label)

    /// The verification code this session last presented. A host that locked
    /// itself (idle lock) or one this phone cannot read a token from needs the
    /// code typed in mid-session; keeping it here means the launch record
    /// treats the host as code-protected instead of dialling it blind on the
    /// next cold start.
    var code by mutableStateOf(host.code)
}

/// Every live session, keyed by host address. The home page renders `sessions`
/// as cards, so switching between two hosts is a page change, never a
/// reconnect; only 断开/× closes a socket.
internal class SessionRegistry(private val context: Context) {
    // Observable on purpose: the app-level branch that decides "session page or
    // home page" reads this map, so a runtime created by sync() recomposes it.
    private val byAddress = mutableStateMapOf<String, SessionRuntime>()
    private val listed = mutableStateListOf<SessionRuntime>()

    /// Every session's state is watched here, not in the UI: the notification
    /// rows must say "重连中"/"需要验证码" even while the home page is not
    /// composed (the app sits behind the lock screen with two hosts open).
    private val scope = kotlinx.coroutines.CoroutineScope(
        kotlinx.coroutines.SupervisorJob() + kotlinx.coroutines.Dispatchers.Main.immediate,
    )
    private val watchers = mutableMapOf<String, kotlinx.coroutines.Job>()

    val sessions: List<SessionRuntime> get() = listed

    fun runtime(address: String): SessionRuntime? = byAddress[address]

    /// Adds the hosts that are new, drops the ones that left the list, and
    /// leaves every surviving socket untouched -- opening a second session
    /// must not reconnect the first.
    fun sync(hosts: List<Host>) {
        val wanted = hosts.map { it.address }.toSet()
        listed.filter { it.host.address !in wanted }.forEach { stale ->
            listed.remove(stale)
            byAddress.remove(stale.host.address)?.connection?.close()
            unwatch(stale.host.address)
        }
        hosts.forEach { host ->
            if (byAddress[host.address] == null) {
                val runtime = SessionRuntime(context, host)
                byAddress[host.address] = runtime
                listed.add(runtime)
                watch(runtime)
                runtime.connection.connect()
            }
        }
        publish()
    }

    private fun watch(runtime: SessionRuntime) {
        val address = runtime.host.address
        watchers[address] = scope.launch {
            runtime.connection.state.collect { publish() }
        }
        // A transfer that keeps running after the user has left the file
        // browser, and one that ends there, are otherwise invisible: the task
        // row lives in a panel that is gone, and the file only shows up later
        // in Download/moLink. Both states are one shade row per session -- the
        // running one carries the progress bar, the ended batch replaces it
        // with the result. One collector drives both so the two can never
        // fight over the same id (a finished batch must not be cancelled by
        // the progress update that follows it).
        watchers["$address/files"] = scope.launch {
            val reported = mutableSetOf<Long>()
            // What the shade currently shows, so the bar is only re-posted
            // when the percentage moves (a chunk every few hundred ms would
            // otherwise post a hundred identical rows).
            var shownPercent = -1
            var shownIndeterminate = false
            runtime.connection.files.tasks.collect { tasks ->
                val hidden = (context as? MoLinkApplication)?.openFilesAddress != address
                val fresh = tasks.filter {
                    (it.status == TransferStatus.DONE || it.status == TransferStatus.FAILED) &&
                        reported.add(it.id)
                }
                // The panel is on screen: its own task rows say everything,
                // and a shade row would duplicate them.
                val line = com.molink.app.transfer.TransferProgress.line(tasks)
                if (!hidden) {
                    if (shownPercent >= 0 || shownIndeterminate) {
                        TransferNotices.clearProgress(context, address)
                        shownPercent = -1
                        shownIndeterminate = false
                    }
                    return@collect
                }
                if (fresh.isNotEmpty()) {
                    val items = fresh.map {
                        com.molink.app.notify.FinishedTransfer(
                            name = it.name,
                            upload = it.kind == TransferKind.UPLOAD,
                            failed = it.status == TransferStatus.FAILED,
                            detail = it.detail,
                        )
                    }
                    val text = com.molink.app.notify.transferNoticeText(items)
                    if (text != null) {
                        TransferNotices.post(
                            context = context,
                            address = address,
                            label = runtime.label,
                            text = text,
                            failed = fresh.any { it.status == TransferStatus.FAILED },
                        )
                        // The result just replaced the bar under the same id;
                        // nothing left to clear or re-post for this emission.
                        shownPercent = -1
                        shownIndeterminate = false
                        if (line == null) return@collect
                    }
                }
                if (line == null) {
                    if (shownPercent >= 0 || shownIndeterminate) {
                        TransferNotices.clearProgress(context, address)
                    }
                    shownPercent = -1
                    shownIndeterminate = false
                } else if (line.indeterminate != shownIndeterminate || line.percent != shownPercent) {
                    TransferNotices.postProgress(context, address, runtime.label, line)
                    shownPercent = line.percent
                    shownIndeterminate = line.indeterminate
                }
            }
        }
    }

    /// 重试 tapped on a notification row. Only a session that is actually
    /// waiting -- a failure a retry can fix, or a reconnect still inside its
    /// backoff -- is restarted; a stale row for a session that has meanwhile
    /// connected (or that wants a verification code) is left alone instead of
    /// opening a second socket over the same runtime.
    fun retry(address: String) {
        val runtime = byAddress[address] ?: return
        val state = runtime.connection.state.value
        val waiting = state is ConnectionState.Failed || state is ConnectionState.Reconnecting
        android.util.Log.i("MolinkNotify", "retry request: $address state=${state::class.simpleName} restarted=$waiting")
        if (waiting) runtime.connection.retryNow()
    }

    /// 取消传输 on the running transfer's shade row: stops that session's
    /// queue in place, keeping the socket and the picture. Returns how many
    /// tasks were stopped, for the log line.
    fun cancelTransfers(address: String): Int {
        val cancelled = byAddress[address]?.connection?.files?.cancelAll() ?: 0
        android.util.Log.i("MolinkNotify", "cancel transfers: $address tasks=$cancelled")
        return cancelled
    }

    fun close(address: String) {
        listed.firstOrNull { it.host.address == address }?.let { listed.remove(it) }
        unwatch(address)
        byAddress.remove(address)?.connection?.close()
        publish()
    }

    /// Both collectors that follow one session (state rows and transfer rows)
    /// go with it; a stale one would keep posting for a host the user already
    /// hung up on, and a running transfer's bar would outlive the session.
    private fun unwatch(address: String) {
        watchers.remove(address)?.cancel()
        watchers.remove("$address/files")?.cancel()
        TransferNotices.clearProgress(context, address)
    }

    fun closeAll() {
        watchers.values.forEach { it.cancel() }
        watchers.clear()
        byAddress.keys.forEach { TransferNotices.clearProgress(context, it) }
        byAddress.values.forEach { it.connection.close() }
        byAddress.clear()
        listed.clear()
        publish()
    }

    /// Re-post the notification rows without touching any socket. The system
    /// permission can change (granted, or switched back on in settings) while
    /// the sessions stay exactly as they are.
    fun refresh() = publish()

    /// While any session exists the process is a foreground one: that is what
    /// lets the sockets outlive the task being swiped away. Each session
    /// contributes a row with its own state, and the group header carries the
    /// count plus "全部断开".
    private fun publish() {
        val rows = listed.map { runtime ->
            com.molink.app.notify.noticeRow(
                address = runtime.host.address,
                label = runtime.label,
                state = runtime.connection.state.value,
            )
        }
        SessionKeepAlive.update(context, rows)
    }
}

/// The live state for the home page's session card. Reading it through a small
/// composable keeps `collectAsState` out of a conditional branch.
@Composable
private fun sessionStateOf(runtime: SessionRuntime): ConnectionState {
    val state by runtime.connection.state.collectAsState()
    return state
}

/// The state of the reachability probe behind a failed card. Read through its
/// own composable for the same reason as [sessionStateOf]: the card should not
/// take the connection apart by hand.
@Composable
private fun sessionRecoveryOf(runtime: SessionRuntime): RecoveryStatus {
    val recovery by runtime.connection.recovery.collectAsState()
    return recovery
}

/// The one line a failed session adds while it waits for the host to come
/// back, kept live while a probe is actually scheduled. Only the card or
/// banner that is being probed recomposes once a second; a failure that needs
/// a person (a code, a host that closed the door) stays still.
@Composable
private fun recoveryNote(state: ConnectionState?, recovery: RecoveryStatus): String? {
    var nowMs by remember(recovery) { mutableStateOf(SystemClock.elapsedRealtime()) }
    LaunchedEffect(recovery.running, recovery.nextAtMs) {
        while (recovery.running) {
            nowMs = SystemClock.elapsedRealtime()
            delay(1_000)
        }
    }
    return if (state is ConnectionState.Failed) recovery.note(nowMs) else null
}

@Composable
private fun MoLinkApp() {
    val context = LocalContext.current
    val store = remember { RecentHostStore(context) }
    val lastStore = remember { LastSessionStore(context) }
    // App-wide preferences (picture placement, video decode, Wi-Fi-only
    // transfers). The picture placement is mirrored into a saveable state so a
    // session already on screen re-lays out as soon as it changes.
    val settings = remember { AppSettings(context) }
    var showSettings by rememberSaveable { mutableStateOf(false) }
    // The camera page sits above the home page: scanning fills the same host
    // list a typed address would, so the session opens the moment the user
    // confirms the code it read.
    var scanOpen by rememberSaveable { mutableStateOf(false) }
    var displayModeWire by rememberSaveable { mutableStateOf(settings.displayMode().wire) }
    var streamDecode by rememberSaveable { mutableStateOf(settings.streamDecode()) }
    var wifiOnlyTransfers by rememberSaveable { mutableStateOf(settings.wifiOnlyTransfers()) }
    var pointerModeWire by rememberSaveable { mutableStateOf(settings.pointerMode().wire) }
    var keepAwake by rememberSaveable { mutableStateOf(settings.keepAwakeInSession()) }
    // The directory an ID connection is looked up in. Empty means the built-in
    // one, shown as such in settings.
    var idServer by rememberSaveable { mutableStateOf(settings.idServer()) }
    // Self-hosted directories often use a self-signed HTTPS certificate. The
    // switch only applies to that custom server; the built-in one is always
    // validated (see net/DirectoryTls).
    var trustServerCert by rememberSaveable { mutableStateOf(settings.trustIdServerCert()) }
    // Which session cards the home page lists. Stored with the other
    // preferences so a phone that hides failed hosts keeps hiding them after a
    // restart; the page still shows the count of everything.
    var sessionFilterWire by rememberSaveable { mutableStateOf(settings.sessionFilter().wire) }
    // Every live session (socket + snapshot) is kept at the app level, so the
    // home page can list several of them and switch between them without a
    // reconnect. The saved state carries the hosts across a process kill; the
    // registry then reconnects what the user had open.
    //
    // A cold start (nothing to restore from the task) brings back the one
    // session that was connected last time. The rule is deliberately narrow:
    // one host, never a host that needed a verification code (the code is not
    // on disk, so it could not be reconnected anyway), and only one that
    // actually reached the host -- an address that never answered stays in the
    // recent list instead of being dialled on every launch. A host that does
    // not answer is probed three times at launch, then the card stops with a
    // 重试 button; a session dropped later keeps its own 15-step backoff.
    val appContext = context.applicationContext
    val app = appContext as MoLinkApplication
    // The registry belongs to the process, not to this composition: a session
    // that was dialled in a previous activity instance (or before the task was
    // swiped away) is adopted here instead of being reconnected or dropped.
    val registry = remember { app.registry }
    val liveHosts = registry.sessions.map { it.host.copy(label = it.label, code = it.code) }

    var autoRestore by rememberSaveable {
        mutableStateOf(lastStore.autoRestoreEnabled())
    }
    var sessionHosts by rememberSaveable(stateSaver = SessionListSaver) {
        mutableStateOf(
            liveHosts.ifEmpty {
                if (autoRestore) {
                    lastStore.load()?.let { saved -> listOf(Host(saved.address, saved.label)) }
                        ?: emptyList()
                } else {
                    emptyList()
                }
            },
        )
    }
    // The address the cold start filled in, so the home page can say that it is
    // restoring a session instead of showing an unexplained card. Only a single
    // restored host gets the hint; a task restore with several sessions does
    // not, and neither does a session the process already had open.
    var autoRestoredAddress by rememberSaveable {
        mutableStateOf(
            if (liveHosts.isNotEmpty()) {
                null
            } else {
                sessionHosts.singleOrNull()
                    ?.takeIf { it.address == lastStore.load()?.address }
                    ?.address
            },
        )
    }
    // Which session the session page is showing. Null means the home page.
    var activeAddress by rememberSaveable { mutableStateOf<String?>(null) }
    var sessionOpen by rememberSaveable { mutableStateOf(false) }
    // Reconcile synchronously with the saved host list: the session page is
    // chosen in the same composition that opens the session, so connecting
    // from a card never flashes the home page first. sync() is idempotent and
    // leaves the sockets already in the registry untouched.
    remember(sessionHosts) { registry.sync(sessionHosts) }
    val sessions = registry.sessions
    // Whether the system would hide the foreground-service notification: false
    // both when the Android 13 permission is denied and when the user turned
    // the app's notifications off in settings.
    var notificationBlocked by remember { mutableStateOf(!notificationsEnabled(context)) }
    // Ask once when the first session appears -- never at launch, so a user who
    // only browses the home page is not interrupted -- and only once per
    // process: a second system dialog after a denial is noise, and the home
    // page points at the system switch instead.
    val notificationPermission = rememberLauncherForActivityResult(
        ActivityResultContracts.RequestPermission(),
    ) { granted ->
        notificationBlocked = !notificationsEnabled(context)
        // The service may have been started while the notification was still
        // suppressed; post it again now that it can be shown.
        if (granted) registry.refresh()
    }
    var notificationAsked by rememberSaveable { mutableStateOf(false) }
    // The switch lives in the system UI; re-read it when the user comes back.
    val notificationSettings = rememberLauncherForActivityResult(
        ActivityResultContracts.StartActivityForResult(),
    ) {
        notificationBlocked = !notificationsEnabled(context)
        // A service promoted while the notification was suppressed keeps only
        // a hidden notification; ask it to post the current one now that the
        // switch is on, or the shade stays empty until the session count
        // changes.
        if (!notificationBlocked && registry.sessions.isNotEmpty()) {
            registry.refresh()
        }
    }
    // Battery optimisation is a system switch, not an app preference: read it
    // from PowerManager and re-read it whenever the page resumes, because the
    // user flips it in the system UI and comes back. Hoisted to this level so
    // the home page hint and the settings card cannot disagree.
    var batteryExempt by remember { mutableStateOf(ignoringBatteryOptimizations(context)) }
    val appLifecycleOwner = LocalLifecycleOwner.current
    DisposableEffect(appLifecycleOwner) {
        val observer = LifecycleEventObserver { _, event ->
            if (event == Lifecycle.Event.ON_RESUME) {
                batteryExempt = ignoringBatteryOptimizations(context)
            }
        }
        appLifecycleOwner.lifecycle.addObserver(observer)
        onDispose { appLifecycleOwner.lifecycle.removeObserver(observer) }
    }
    val openBatterySettings = {
        context.activityOrNull()?.let { openBatteryOptimizationSettings(it) }
        Unit
    }
    LaunchedEffect(sessions.size) {
        if (sessions.isNotEmpty() &&
            !notificationAsked &&
            Build.VERSION.SDK_INT >= Build.VERSION_CODES.TIRAMISU &&
            ContextCompat.checkSelfPermission(
                context,
                Manifest.permission.POST_NOTIFICATIONS,
            ) != PackageManager.PERMISSION_GRANTED
        ) {
            notificationAsked = true
            notificationPermission.launch(Manifest.permission.POST_NOTIFICATIONS)
        }
    }
    val active = activeAddress?.let { registry.runtime(it) }
    // Recent hosts live in the app's preferences, so they are still there after
    // the process is killed or the app is updated. Only address and label are
    // kept; a verification code is never written to disk.
    val recents = remember { mutableStateListOf<Host>() }
    // One place turns the store's entries into the list the home page renders,
    // so a star, a rename and a new connection all refresh from the same
    // ordering (pinned first, then most recent).
    fun refreshRecents(saved: List<com.molink.app.store.RecentHost> = store.list()) {
        recents.clear()
        saved.forEach {
            recents.add(
                Host(it.address, it.label, lastUsed = it.lastUsed, favorite = it.favorite),
            )
        }
    }
    remember { refreshRecents() }

    // An explicitly ended session leaves the launch record: what the user
    // disconnected stays closed. If another host is still open, it becomes the
    // one to bring back next time.
    fun rememberLast(hosts: List<Host>) {
        val candidate = hosts.lastOrNull { it.code.isBlank() }
        if (candidate == null) lastStore.clear()
        else lastStore.save(candidate.address, candidate.label)
    }

    // The launch record follows a real connection, not a tap on 连接: a host
    // that answered is what a cold start brings back. A code-protected host is
    // skipped because the code is never stored. Reconnecting also refreshes the
    // recent list, since the card here is a connection like any other.
    val sessionKey = sessions.map { it.host.address }
    LaunchedEffect(sessionKey) {
        sessions.forEach { runtime ->
            launch {
                runtime.connection.state.collect { state ->
                    if (state is ConnectionState.Connected && runtime.code.isBlank()) {
                        lastStore.save(runtime.host.address, runtime.label)
                        refreshRecents(store.remember(runtime.host.address, runtime.label))
                    }
                }
            }
        }
    }

    // One place opens a session for a host, whether the address was typed,
    // picked from the recent list or read out of a QR code: the recents entry
    // and the saved host list are updated the same way, so a scanned host
    // behaves exactly like a typed one.
    fun connectHost(host: Host) {
        refreshRecents(store.remember(host.address, host.label))
        // A host that is already open is switched to, not reconnected;
        // otherwise the new session joins the list.
        if (sessionHosts.none { it.address == host.address }) {
            sessionHosts = sessionHosts + host
        }
        activeAddress = host.address
        sessionOpen = true
    }

    // Picture placement and pointer style are reachable from two places: the
    // settings page and, for a session already on screen, the 画面 panel. One
    // pair of writers keeps the two surfaces from disagreeing: both the live
    // page state and the stored preference move together.
    fun applyDisplayMode(mode: DisplayMode) {
        displayModeWire = mode.wire
        settings.setDisplayMode(mode)
    }
    fun applyPointerMode(mode: PointerMode) {
        pointerModeWire = mode.wire
        settings.setPointerMode(mode)
    }

    // A tap on a session's notification row asks for that host. The address
    // arrives through the Application because the activity is singleTop: the
    // request can land while the session page is already showing another host.
    // A transfer result opens the session on its file browser: the tap was
    // about a file, and hunting for the folder again is not the follow-up the
    // user asked for. The flag is consumed by the page once it has opened the
    // panel.
    val openFilesRequest by app.openFilesRequest.collectAsState()
    var openFilesOnEntry by remember { mutableStateOf(false) }
    LaunchedEffect(openFilesRequest, sessionHosts) {
        val address = openFilesRequest ?: return@LaunchedEffect
        app.consumeOpenFiles()
        if (sessionHosts.any { it.address == address }) {
            activeAddress = address
            sessionOpen = true
            openFilesOnEntry = true
        }
    }

    val openRequest by app.openRequest.collectAsState()
    LaunchedEffect(openRequest, sessionHosts) {
        val address = openRequest ?: return@LaunchedEffect
        app.consumeOpen()
        android.util.Log.i(
            "MolinkNotify",
            "open request handled: $address open=${sessionHosts.any { it.address == address }}",
        )
        if (sessionHosts.any { it.address == address }) {
            activeAddress = address
            sessionOpen = true
        } else {
            // The row outlived the registry (the process was restarted and the
            // session was not restored): dial it again from the saved list.
            recents.firstOrNull { it.address == address }?.let { connectHost(it) }
        }
    }

    if (scanOpen) {
        QrScannerScreen(
            onClose = { scanOpen = false },
            onConnect = { target ->
                scanOpen = false
                target.address()?.let { address ->
                    connectHost(Host(address, target.label(), ""))
                }
            },
        )
    } else if (showSettings) {
        SettingsScreen(
            displayMode = DisplayMode.fromWire(displayModeWire),
            streamDecode = streamDecode,
            wifiOnlyTransfers = wifiOnlyTransfers,
            pointerMode = PointerMode.fromWire(pointerModeWire),
            keepAwake = keepAwake,
            batteryExempt = batteryExempt,
            onOpenBattery = openBatterySettings,
            idServer = idServer,
            trustServerCert = trustServerCert,
            onDisplayMode = ::applyDisplayMode,
            onStreamDecode = { enabled ->
                streamDecode = enabled
                settings.setStreamDecode(enabled)
            },
            onWifiOnlyTransfers = { enabled ->
                wifiOnlyTransfers = enabled
                settings.setWifiOnlyTransfers(enabled)
            },
            onPointerMode = ::applyPointerMode,
            onKeepAwake = { enabled ->
                keepAwake = enabled
                settings.setKeepAwakeInSession(enabled)
            },
            onIdServer = { url ->
                idServer = url
                settings.setIdServer(url)
            },
            onTrustServerCert = { enabled ->
                trustServerCert = enabled
                settings.setTrustIdServerCert(enabled)
            },
            onBack = { showSettings = false },
        )
    } else if (sessionOpen && active != null) {
        // Keyed on the host: switching sessions from inside the page mounts a
        // fresh page state (zoom, panel flags, the cached picture, the IME
        // buffer), exactly as returning to the home page would. The sockets
        // live in the registry and are untouched.
        key(active.host.address) {
            SessionScreen(
                // The session page shows the name the user gave the card; the
                // address stays what the connection is keyed on.
                host = active.host.copy(label = active.label),
                connection = active.connection,
                snapshot = active.snapshot,
                sessions = sessions,
                displayMode = DisplayMode.fromWire(displayModeWire),
                pointerMode = PointerMode.fromWire(pointerModeWire),
                onDisplayMode = ::applyDisplayMode,
                onPointerMode = ::applyPointerMode,
                keepAwake = keepAwake,
                openFilesOnEntry = openFilesOnEntry,
                onOpenFilesConsumed = { openFilesOnEntry = false },
                onHide = { sessionOpen = false },
                // A code typed on the session page is the session's credential from
                // now on: the saved host list carries it (so a rotation or a task
                // restore keeps the same connection) and the launch record stops
                // treating this host as one it can dial without a code.
                onSubmitCode = { value ->
                    val code = value.trim()
                    if (code.isNotEmpty()) {
                        active.code = code
                        sessionHosts = sessionHosts.map {
                            if (it.address == active.host.address) it.copy(code = code) else it
                        }
                        active.connection.submitCode(code)
                    }
                },
                // The second factor never reaches the saved host list: it expires
                // in 30 s and is not a credential a later launch could use.
                onSubmitTotp = { value -> active.connection.submitTotp(value) },
                onDisconnect = {
                    sessionOpen = false
                    val left = sessionHosts.filterNot { it.address == active.host.address }
                    sessionHosts = left
                    rememberLast(left)
                    if (activeAddress == active.host.address) activeAddress = null
                },
                // A tap on another session in the toolbar's list is a page change,
                // never a reconnect: every session in the list already owns its
                // socket. A tap on an address the list no longer holds is ignored.
                onSwitchSession = { address ->
                    if (sessionHosts.any { it.address == address }) {
                        activeAddress = address
                        sessionOpen = true
                    }
                },
        )
        }
    } else {
        HomeScreen(
            recents = recents,
            sessions = sessions,
            restoredAddress = autoRestoredAddress,
            notificationBlocked = notificationBlocked,
            // The system's own battery-optimisation switch, which decides
            // whether a background session keeps its network while the screen
            // is off; the card below the notification one sends the user to it.
            batteryExempt = batteryExempt,
            onOpenBatterySettings = openBatterySettings,
            autoRestore = autoRestore,
            sessionFilter = SessionFilter.fromWire(sessionFilterWire),
            onSelectSessionFilter = { filter ->
                sessionFilterWire = filter.wire
                settings.setSessionFilter(filter)
            },
            onToggleAutoRestore = { enabled ->
                autoRestore = enabled
                lastStore.setAutoRestore(enabled)
                // Turning it off must not drop the record: the switch only
                // decides whether the next launch dials it.
                if (!enabled) autoRestoredAddress = null
            },
            // One tap to the only place the notification switch lives. The
            // system page returns with the current state, which re-enables the
            // banner decision above.
            onOpenNotificationSettings = {
                val app = context.packageName
                val intent = Intent(Settings.ACTION_APP_NOTIFICATION_SETTINGS)
                    .putExtra(Settings.EXTRA_APP_PACKAGE, app)
                runCatching { notificationSettings.launch(intent) }
                    .onFailure {
                        notificationSettings.launch(
                            Intent(
                                Settings.ACTION_APPLICATION_DETAILS_SETTINGS,
                                Uri.parse("package:$app"),
                            ),
                        )
                    }
            },
            onOpenSession = { runtime ->
                activeAddress = runtime.host.address
                sessionOpen = true
            },
            // Same route the transfer notification takes: the page opens with
            // the file browser already showing this session's queue.
            onOpenFiles = { runtime -> app.requestOpen(runtime.host.address, files = true) },
            onRetrySession = { runtime -> runtime.connection.connect() },
            // A rename is local: the card and the toolbar change at once, and
            // the name is written to the recent-host list so it is still there
            // after a restart. The live Host entry is updated too, because the
            // saved session list is what a process restore rebuilds from.
            onRenameSession = { runtime, name ->
                val label = name.trim().ifBlank { runtime.host.address }
                runtime.label = label
                sessionHosts = sessionHosts.map {
                    if (it.address == runtime.host.address) it.copy(label = label) else it
                }
                store.rename(runtime.host.address, label)
                // The launch record stores the name too, so a renamed host
                // comes back with the name the user gave it.
                if (lastStore.load()?.address == runtime.host.address) {
                    lastStore.save(runtime.host.address, label)
                }
                refreshRecents()
            },
            onStopSession = { runtime ->
                val left = sessionHosts.filterNot { it.address == runtime.host.address }
                sessionHosts = left
                rememberLast(left)
                if (activeAddress == runtime.host.address) activeAddress = null
            },
            // Closing the list drops every saved host at once; the registry's
            // reconciler then closes each socket, so no card is left behind.
            onStopAllSessions = {
                sessionHosts = emptyList()
                rememberLast(emptyList())
                activeAddress = null
            },
            onConnect = { host -> connectHost(host) },
            onScan = { scanOpen = true },
            onForget = { host ->
                refreshRecents(store.forget(host.address))
                // The launch record is what a cold start dials. Removing the
                // host from the list while that record still points at it made
                // "移除" undo itself on the next launch (the session came back
                // and re-added the row), so forget it too. An open session is
                // untouched here; it just stops being the one restored.
                if (lastStore.load()?.address == host.address) {
                    lastStore.clear()
                    android.util.Log.i("MolinkHome", "recents forget=${host.address} launch record cleared")
                }
            },
            // Clearing the list also clears the launch record: a host that is
            // no longer on the page must not come back by itself on the next
            // start. No session is closed here -- open ones keep running.
            onClearRecents = {
                val cleared = recents.map { it.address }.toSet()
                val left = store.clearAll()
                val last = lastStore.load()
                val launchCleared = last != null && last.address in cleared
                if (launchCleared) lastStore.clear()
                refreshRecents(left)
                android.util.Log.i(
                    "MolinkHome",
                    "recents clear count=${cleared.size} launchCleared=$launchCleared",
                )
            },
            onToggleFavorite = { host ->
                refreshRecents(store.setFavorite(host.address, !host.favorite))
            },
            onOpenSettings = { showSettings = true },
        )
    }
}

/// Whether the app's notifications would actually appear. False both when the
/// Android 13 runtime permission was denied and when the user switched the
/// app's notifications off in system settings.
private fun notificationsEnabled(context: Context): Boolean =
    NotificationManagerCompat.from(context).areNotificationsEnabled()

/// A short "when" for a recent host: the clock time for today, "昨天" for
/// yesterday, the date for anything older. Null when the stored entry came
/// from a build that did not keep a timestamp.
private fun recencyLabel(lastUsed: Long): String? {
    if (lastUsed <= 0L) return null
    val zone = ZoneId.systemDefault()
    val at = Instant.ofEpochMilli(lastUsed).atZone(zone)
    val today = LocalDate.now(zone)
    val day = when (at.toLocalDate()) {
        today -> "今天"
        today.minusDays(1) -> "昨天"
        else -> "${at.monthValue}月${at.dayOfMonth}日"
    }
    val clock = "%02d:%02d".format(at.hour, at.minute)
    return "上次连接 · $day $clock"
}

/// The home page's "a session is running" card. It is the visible proof that
/// leaving the session page did not hang up, and the only place a hidden
/// session can be resumed or ended -- a forgotten socket must never stay open.
@Composable
private fun LiveSessionCard(
    label: String,
    address: String,
    state: ConnectionState?,
    recovery: RecoveryStatus,
    /// The session's last picture, so a phone holding two hosts can tell the
    /// desktops apart at a glance instead of reading addresses.
    snapshot: SessionSnapshot,
    /// What this session is doing with files right now, or null. The queue's
    /// own rows live in the file browser, so a transfer that outlives the page
    /// would otherwise be invisible here.
    transfer: TransferCardLine?,
    onOpen: () -> Unit,
    onRetry: () -> Unit,
    onRename: () -> Unit,
    onStop: () -> Unit,
    /// Opens the session on its file browser: the transfer line is the one
    /// control that leads somewhere useful for a running or failed row.
    onOpenFiles: () -> Unit,
) {
    val accent = Color(0xFF5EEAD4)
    val probeNote = recoveryNote(state, recovery)
    // Published by the snapshot's writer thread when the session page saves
    // its last frame (and once from disk on the first home-page look), so the
    // card fills in without the UI thread ever decoding a full-screen JPEG.
    val preview by snapshot.preview.collectAsState()
    LaunchedEffect(address) {
        if (snapshot.preview.value == null) {
            withContext(Dispatchers.IO) { snapshot.ensurePreview() }
        }
    }
    val (summary, tint) = when (state) {
        is ConnectionState.Connected ->
            "已连接 · ${state.session.screenWidth}×${state.session.screenHeight}" to accent
        is ConnectionState.Connecting -> state.message to Color(0xFFA8B5C7)
        is ConnectionState.Reconnecting ->
            "连接中断，正在重连（第 ${state.attempt} 次）" to Color(0xFFFFC66D)
        is ConnectionState.Failed -> state.message to Color(0xFFFF8F87)
        ConnectionState.Idle, null -> "已断开" to Color(0xFFA8B5C7)
    }
    Surface(
        color = MaterialTheme.colorScheme.surface,
        shape = RoundedCornerShape(12.dp),
        modifier = Modifier
            .fillMaxWidth()
            .border(1.dp, accent.copy(alpha = 0.45f), RoundedCornerShape(12.dp)),
    ) {
        Column(Modifier.padding(horizontal = 14.dp, vertical = 12.dp)) {
            Row(verticalAlignment = Alignment.Top) {
                SessionPreview(preview?.asImageBitmap(), live = state is ConnectionState.Connected)
                Spacer(Modifier.width(12.dp))
                Column(Modifier.weight(1f)) {
                    Row(verticalAlignment = Alignment.CenterVertically) {
                        Box(
                            modifier = Modifier
                                .size(8.dp)
                                .background(tint, RoundedCornerShape(50)),
                        )
                        Spacer(Modifier.width(10.dp))
                        Text(label, color = MaterialTheme.colorScheme.onSurface)
                    }
                    Text(
                        summary,
                        fontSize = 12.sp,
                        color = tint,
                        // A failure's copy is a full sentence with the fix in
                        // its tail ("…还要在主机「偏好设置 → 安全」里打开
                        // 「允许局域网/IP 访问」"). Two lines cut that off right
                        // where the user needs it, so failures get more room;
                        // status lines still stay short.
                        maxLines = if (state is ConnectionState.Failed) 4 else 2,
                        overflow = TextOverflow.Ellipsis,
                    )
                    // A renamed session keeps its address here: the name is
                    // local, the address is what actually identifies the host.
                    if (label != address) {
                        Text(
                            address,
                            fontSize = 11.sp,
                            color = MaterialTheme.colorScheme.onSurface.copy(alpha = 0.5f),
                            maxLines = 1,
                            overflow = TextOverflow.Ellipsis,
                        )
                    }
                    // The failure sentence is the reason; this line is what the
                    // app is doing about it, so a card under automatic recovery
                    // does not read as "stuck, tap 重试".
                    if (probeNote != null) {
                        Text(
                            probeNote,
                            fontSize = 11.sp,
                            color = MaterialTheme.colorScheme.onSurface.copy(alpha = 0.62f),
                            maxLines = 2,
                            overflow = TextOverflow.Ellipsis,
                        )
                    }
                    // A download or upload keeps running after the file page
                    // is left; this line is where its progress (or failure) is
                    // still visible, and tapping it goes back to the queue.
                    if (transfer != null) {
                        Text(
                            transfer.text,
                            fontSize = 11.sp,
                            color = if (transfer.failed) Color(0xFFFF8F87) else accent.copy(alpha = 0.9f),
                            maxLines = 1,
                            overflow = TextOverflow.Ellipsis,
                            modifier = Modifier
                                .padding(top = 4.dp)
                                .clip(RoundedCornerShape(6.dp))
                                .clickable(onClick = onOpenFiles)
                                .padding(vertical = 4.dp),
                        )
                    }
                }
                // The pencil sits on the title row so the action row stays
                // three buttons wide on a narrow phone.
                IconButton(onClick = onRename, modifier = Modifier.size(32.dp)) {
                    Icon(
                        Icons.Filled.Edit,
                        contentDescription = "重命名",
                        tint = MaterialTheme.colorScheme.onSurface.copy(alpha = 0.55f),
                        modifier = Modifier.size(16.dp),
                    )
                }
            }
            Row(
                modifier = Modifier.fillMaxWidth(),
                horizontalArrangement = Arrangement.End,
                verticalAlignment = Alignment.CenterVertically,
            ) {
                if (state is ConnectionState.Failed) {
                    TextButton(onClick = onRetry) { Text("重试", fontSize = 12.sp) }
                }
                TextButton(onClick = onStop) {
                    Text("断开", fontSize = 12.sp, color = Color(0xFFFF8F87))
                }
                TextButton(onClick = onOpen) { Text("返回会话", fontSize = 12.sp) }
            }
        }
    }
}

@Composable
private fun SessionPreview(preview: ImageBitmap?, live: Boolean) {
    // 16:9 at 92×52 dp: big enough to recognise a desktop, small enough that a
    // card with four lines of failure copy still fits on a portrait phone.
    val shape = RoundedCornerShape(8.dp)
    Box(
        modifier = Modifier
            .width(92.dp)
            .height(52.dp)
            .clip(shape)
            .background(Color(0xFF131B28))
            .border(1.dp, Color(0xFF3A4C62), shape),
        contentAlignment = Alignment.Center,
    ) {
        if (preview != null) {
            Image(
                bitmap = preview,
                contentDescription = null,
                contentScale = ContentScale.Crop,
                modifier = Modifier.fillMaxSize(),
            )
            // A session that is not showing a live picture keeps its last one
            // dimmed, so the status line is still what reads first.
            if (!live) {
                Box(
                    Modifier
                        .fillMaxSize()
                        .background(Color(0xFF151D2B).copy(alpha = 0.45f)),
                )
            }
        } else {
            // No picture yet (tile-only host, or a session that failed before
            // its first frame): the same box with a monitor glyph, so cards
            // keep one height instead of jumping as pictures arrive.
            Icon(
                Icons.Filled.Computer,
                contentDescription = null,
                tint = Color(0xFFA8B5C7).copy(alpha = 0.3f),
                modifier = Modifier.size(22.dp),
            )
        }
    }
}

@Composable
private fun SessionFilterChip(
    label: String,
    selected: Boolean,
    onClick: () -> Unit,
) {
    val accent = Color(0xFF5EEAD4)
    Surface(
        color = if (selected) accent else MaterialTheme.colorScheme.surface,
        shape = RoundedCornerShape(50),
        modifier = Modifier
            .border(
                1.dp,
                if (selected) accent else Color(0xFF3A4C62),
                RoundedCornerShape(50),
            )
            .clickable(onClick = onClick),
    ) {
        Text(
            label,
            fontSize = 12.sp,
            color = if (selected) {
                Color(0xFF052E28)
            } else {
                MaterialTheme.colorScheme.onSurface.copy(alpha = 0.8f)
            },
            modifier = Modifier.padding(horizontal = 12.dp, vertical = 5.dp),
        )
    }
}

@Composable
private fun FirstRunGuide() {
    // A first launch used to show one grey line ("还没有最近连接"), which tells
    // a new user nothing about where the ID comes from or why a phone cannot
    // reach a desktop. The three steps mirror what actually has to happen on
    // the host before this page can work.
    Surface(
        color = MaterialTheme.colorScheme.surface,
        shape = RoundedCornerShape(12.dp),
        modifier = Modifier
            .fillMaxWidth()
            .border(1.dp, MaterialTheme.colorScheme.outline, RoundedCornerShape(12.dp)),
    ) {
        Column(
            modifier = Modifier.padding(horizontal = 14.dp, vertical = 12.dp),
            verticalArrangement = Arrangement.spacedBy(8.dp),
        ) {
            Row(verticalAlignment = Alignment.CenterVertically) {
                Icon(
                    Icons.Filled.Computer,
                    contentDescription = null,
                    tint = MaterialTheme.colorScheme.primary,
                    modifier = Modifier.size(20.dp),
                )
                Spacer(Modifier.width(8.dp))
                Text(
                    "连接第一台主机",
                    fontSize = 15.sp,
                    color = MaterialTheme.colorScheme.onSurface,
                )
            }
            GuideStep("1", "在电脑上打开 moLink，首页有设备 ID 或 IP 地址。")
            GuideStep("2", "把 ID 或地址填在上面，点「连接」。")
            GuideStep("3", "有验证码就填进第二栏；连上后画面在这里。")
            Text(
                "只填 IP 时默认端口 28418；电脑端需在 偏好设置 → 安全 里允许局域网/IP 访问。",
                fontSize = 11.5.sp,
                color = MaterialTheme.colorScheme.onSurface.copy(alpha = 0.55f),
            )
        }
    }
}

@Composable
private fun GuideStep(index: String, text: String) {
    Row(horizontalArrangement = Arrangement.spacedBy(8.dp)) {
        Box(
            modifier = Modifier
                .size(18.dp)
                .background(MaterialTheme.colorScheme.primary.copy(alpha = 0.16f), RoundedCornerShape(50)),
            contentAlignment = Alignment.Center,
        ) {
            Text(index, fontSize = 11.sp, color = MaterialTheme.colorScheme.primary)
        }
        Text(
            text,
            fontSize = 12.sp,
            lineHeight = 17.sp,
            color = MaterialTheme.colorScheme.onSurface.copy(alpha = 0.72f),
        )
    }
}

/// The page title and the gear, shared by both home layouts so the header does
/// not scroll away and settings stays reachable with a full list of cards.
@Composable
private fun HomeHeader(onOpenSettings: () -> Unit) {
    Row(
        modifier = Modifier.fillMaxWidth(),
        verticalAlignment = Alignment.CenterVertically,
    ) {
        Text(
            "moLink",
            fontSize = 30.sp,
            color = MaterialTheme.colorScheme.onBackground,
            modifier = Modifier.weight(1f),
        )
        // Settings used to have no home; the gear is the one place they live,
        // and it sits on the title row so it costs no vertical space.
        IconButton(onClick = onOpenSettings, modifier = Modifier.size(40.dp)) {
            Icon(
                Icons.Filled.Settings,
                contentDescription = "设置",
                tint = MaterialTheme.colorScheme.onBackground.copy(alpha = 0.7f),
                modifier = Modifier.size(22.dp),
            )
        }
    }
}

@Composable
private fun HomeScreen(
    recents: List<Host>,
    sessions: List<SessionRuntime>,
    // Address the cold start brought back, while it is still connecting; the
    // card gets a line explaining where it came from.
    restoredAddress: String?,
    // Whether the system would suppress the session notification. The page
    // then explains the consequence and links to the system switch.
    notificationBlocked: Boolean,
    onOpenNotificationSettings: () -> Unit,
    // Whether the system exempts the app from battery optimisation. A session
    // can stay connected with the screen off only if it does; the card is
    // shown while sessions are open and the exemption is missing.
    batteryExempt: Boolean,
    onOpenBatterySettings: () -> Unit,
    // Whether a cold start dials the remembered host; the switch at the foot
    // of the page owns it.
    autoRestore: Boolean,
    onToggleAutoRestore: (Boolean) -> Unit,
    // Whether the card list shows every socket or only the ones still trying
    // to paint; the choice is app-wide and persisted.
    sessionFilter: SessionFilter,
    onSelectSessionFilter: (SessionFilter) -> Unit,
    onOpenSession: (SessionRuntime) -> Unit,
    // Card's transfer line: the session page opens on its file browser, the
    // same destination a finished-transfer notification leads to.
    onOpenFiles: (SessionRuntime) -> Unit,
    onRetrySession: (SessionRuntime) -> Unit,
    onRenameSession: (SessionRuntime, String) -> Unit,
    onStopSession: (SessionRuntime) -> Unit,
    onStopAllSessions: () -> Unit,
    onConnect: (Host) -> Unit,
    // The camera page: a host's QR code carries its ID, address and port, which
    // is faster than typing them on a phone keyboard.
    onScan: () -> Unit,
    onForget: (Host) -> Unit,
    onClearRecents: () -> Unit,
    onToggleFavorite: (Host) -> Unit,
    onOpenSettings: () -> Unit,
) {
    var address by rememberSaveable { mutableStateOf("") }
    var code by rememberSaveable { mutableStateOf("") }
    var error by remember { mutableStateOf<String?>(null) }
    // Which session the rename dialog is editing, and the name being typed.
    var renaming by remember { mutableStateOf<SessionRuntime?>(null) }
    var renameText by remember { mutableStateOf("") }
    var confirmStopAll by remember { mutableStateOf(false) }
    // Clearing the whole recent list removes the only visible list of hosts on
    // this page, so it asks once instead of acting on one tap.
    var confirmClearRecents by remember { mutableStateOf(false) }
    // The battery card protects a running connection, not a dead card: only a
    // session that is connected or trying counts. Its state is read the same
    // way the cards read theirs.
    val liveSessionCount = sessions.count {
        val state = it.connection.state.value
        state is ConnectionState.Connected ||
            state is ConnectionState.Connecting ||
            state is ConnectionState.Reconnecting
    }

    // The page has two independent jobs -- connecting (form) and watching
    // (session cards, recents) -- so they are built as blocks and then placed
    // either stacked (portrait) or side by side (landscape, tablet). The
    // connect button is its own block because the wide layout keeps it pinned
    // to the bottom of the form column: in a 1080 px-high landscape window the
    // form filled the column and the primary action was cut off at the edge.
    val formFields: @Composable ColumnScope.() -> Unit = {
        Text(
            "输入对方 ID 或地址连接",
            fontSize = 14.sp,
            color = MaterialTheme.colorScheme.onBackground.copy(alpha = 0.65f),
        )
        // The address field sits directly under the hint that asks for it:
        // with a live session card the form used to start below the card, and
        // in landscape it slid off screen with no hint nearby. Connecting is
        // still the first task on this page; the session list follows.
        OutlinedTextField(
            value = address,
            onValueChange = { address = it; error = null },
            modifier = Modifier.fillMaxWidth(),
            singleLine = true,
            label = { Text("远程 ID / 地址") },
            keyboardOptions = KeyboardOptions(imeAction = ImeAction.Go),
            isError = error != null,
            supportingText = { if (error != null) Text(error!!) },
            trailingIcon = {
                IconButton(onClick = onScan, modifier = Modifier.size(44.dp)) {
                    Icon(
                        Icons.Filled.QrCodeScanner,
                        contentDescription = "扫码连接",
                        tint = MaterialTheme.colorScheme.primary,
                        modifier = Modifier.size(22.dp),
                    )
                }
            },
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
    }

    val connectButton: @Composable () -> Unit = {
        Button(
            onClick = {
                val value = address.trim()
                // A directory ID is typed as `F2W-KSE-44Y` (or without the
                // dashes); store the grouped form so the card and the recent
                // list show what the host screen shows.
                val id = if (DeviceId.looksLikeId(value)) DeviceId.normalize(value) else null
                val canonical = id?.let { DeviceId.display(it) } ?: value
                val alreadyOpen = sessions.any { it.host.address == canonical }
                when {
                    value.isEmpty() -> error = "先输入对方 ID 或地址"
                    // Refuse a typo here: creating a session for an address
                    // the connection cannot parse only lands on an error page.
                    id == null && MolinkAddress.parse(value) == null ->
                        error = "地址格式不正确，请填写主机地址（例如 192.168.1.10:28418）或 9 位设备 ID"
                    !alreadyOpen && sessions.size >= MAX_SESSIONS ->
                        error = "同时最多 $MAX_SESSIONS 个会话，先在卡片上断开一个"
                    else -> onConnect(Host(canonical, canonical, code.trim()))
                }
            },
            modifier = Modifier.fillMaxWidth().height(48.dp),
            shape = RoundedCornerShape(50),
        ) {
            Icon(Icons.Filled.PlayArrow, contentDescription = null)
            Spacer(Modifier.width(8.dp))
            Text("连接")
        }
    }

    val listContent: @Composable ColumnScope.() -> Unit = {
        // Every session that is still connected stays listed here while the
        // user is on this page; tapping a card's button goes back to that
        // picture without a reconnect. Several hosts can run side by side.
        if (sessions.isNotEmpty()) {
            // Cards are ordered by the name the user sees, not by the order
            // the sockets were opened: several sessions are easier to find
            // when a rename also moves the card, and the address breaks ties
            // so the order never wobbles between recompositions.
            val ordered = sessions.sortedWith(
                compareBy<SessionRuntime> { it.label.lowercase() }
                    .thenBy { it.host.address },
            )
            // Read each card's state once: the filter and the card itself must
            // agree on the same snapshot (sessionStateOf is composable).
            val cards = ordered.map { it to sessionStateOf(it) }
            val activeCount = cards.count { SessionFilter.ACTIVE.shows(it.second) }
            val shown = cards.filter { sessionFilter.shows(it.second) }
            // A dead host keeps its card but owns no job any more: one failed
            // link can leave several such cards (a Wi-Fi outage fails every
            // socket at once), and restarting them one by one is a page full
            // of taps. Retry covers the ones the filter may be hiding too.
            val failed = cards.filter { SessionRetry.isRetryable(it.second) }
            Row(
                modifier = Modifier.fillMaxWidth(),
                verticalAlignment = Alignment.CenterVertically,
            ) {
                Text(
                    // A failed socket is listed here too, so "进行中的会话"
                    // would promise a live session above a red card. Count it
                    // separately rather than renaming the section: the number
                    // that matters is how many are actually running.
                    if (activeCount == cards.size) {
                        "进行中的会话 · ${cards.size}"
                    } else {
                        "会话 · ${cards.size} · 进行中 $activeCount"
                    },
                    modifier = Modifier.weight(1f),
                    fontSize = 13.sp,
                    color = MaterialTheme.colorScheme.onBackground.copy(alpha = 0.6f),
                )
                if (failed.isNotEmpty()) {
                    TextButton(
                        onClick = { failed.forEach { (runtime, _) -> onRetrySession(runtime) } },
                    ) {
                        Text(
                            SessionRetry.label(failed.size),
                            fontSize = 12.sp,
                            color = MaterialTheme.colorScheme.primary,
                        )
                    }
                }
                // Ending several sockets one card at a time is the common way
                // out of a multi-session phone; this is the one-tap version.
                TextButton(onClick = { confirmStopAll = true }) {
                    Text("全部断开", fontSize = 12.sp, color = Color(0xFFFF8F87))
                }
            }
            // The toggle only earns its space when some card is held back:
            // with every session live, 仅活动 would list the same set. It must
            // also stay reachable when the filter hides the *only* card (one
            // failed host left), or the user is stuck with an empty list.
            if (activeCount < cards.size) {
                Row(horizontalArrangement = Arrangement.spacedBy(8.dp)) {
                    SessionFilterChip(
                        label = "全部 · ${cards.size}",
                        selected = sessionFilter == SessionFilter.ALL,
                        onClick = { onSelectSessionFilter(SessionFilter.ALL) },
                    )
                    SessionFilterChip(
                        label = "仅活动 · $activeCount",
                        selected = sessionFilter == SessionFilter.ACTIVE,
                        onClick = { onSelectSessionFilter(SessionFilter.ACTIVE) },
                    )
                }
            }
            if (shown.isEmpty()) {
                Text(
                    "没有进行中的会话，失败的会话已折叠；点「全部」可以看到并重试或断开。",
                    fontSize = 12.sp,
                    color = MaterialTheme.colorScheme.onBackground.copy(alpha = 0.55f),
                )
            }
            // Cards are bucketed by what the socket can do right now: with a
            // live host, a dialling one and a dead one on the page, a flat list
            // makes the eye read every status line to find the picture. The
            // name sort above still decides the order inside each bucket.
            val sections = SessionGroups.group(shown)
            // One bucket needs no heading -- it would just repeat the chip count.
            val showSectionHeads = sections.size > 1
            sections.forEach { (bucket, members) ->
                if (showSectionHeads) {
                    Text(
                        "${bucket.label} · ${members.size}",
                        fontSize = 11.sp,
                        color = when (bucket) {
                            SessionBucket.LIVE -> Color(0xFF5EEAD4).copy(alpha = 0.85f)
                            SessionBucket.DIALING -> Color(0xFFFFC66D).copy(alpha = 0.85f)
                            SessionBucket.OFFLINE -> Color(0xFFFF8F87).copy(alpha = 0.85f)
                        },
                    )
                }
                members.forEach { (runtime, state) ->
                    val tasks by runtime.connection.files.tasks.collectAsState()
                    LiveSessionCard(
                        label = runtime.label,
                        address = runtime.host.address,
                        state = state,
                        recovery = sessionRecoveryOf(runtime),
                        snapshot = runtime.snapshot,
                        transfer = TransferQueue.cardLine(tasks),
                        onOpen = { onOpenSession(runtime) },
                        onRetry = { onRetrySession(runtime) },
                        onRename = {
                            renameText = runtime.label
                            renaming = runtime
                        },
                        onStop = { onStopSession(runtime) },
                        onOpenFiles = { onOpenFiles(runtime) },
                    )
                    // The app dialled this host on its own at launch; say so until
                    // the picture is back, so the card does not look accidental.
                    if (runtime.host.address == restoredAddress &&
                        (state is ConnectionState.Connecting || state is ConnectionState.Reconnecting)
                    ) {
                        Text(
                            "正在恢复上次的会话，连上后点「返回会话」继续。",
                            fontSize = 12.sp,
                            color = MaterialTheme.colorScheme.onBackground.copy(alpha = 0.55f),
                        )
                    }
                }
            }
        }
        if (notificationBlocked && sessions.isNotEmpty()) {
            // Without the notification the foreground service is invisible:
            // the user cannot see that sessions are running or hang them up
            // from the shade, and Android is free to reclaim the process. One
            // short card names the consequence and the fix.
            Surface(
                color = MaterialTheme.colorScheme.surface,
                shape = RoundedCornerShape(12.dp),
                modifier = Modifier
                    .fillMaxWidth()
                    .border(
                        1.dp,
                        Color(0xFFFF8F87).copy(alpha = 0.45f),
                        RoundedCornerShape(12.dp),
                    ),
            ) {
                Column(Modifier.padding(horizontal = 14.dp, vertical = 12.dp)) {
                    Text("通知权限未开启", color = MaterialTheme.colorScheme.onSurface)
                    Text(
                        "会话在后台时系统可能随时回收；开启后可从通知看到会话并一键全部断开。",
                        fontSize = 12.sp,
                        color = MaterialTheme.colorScheme.onSurface.copy(alpha = 0.65f),
                    )
                    Row(
                        modifier = Modifier.fillMaxWidth(),
                        horizontalArrangement = Arrangement.End,
                    ) {
                        TextButton(onClick = onOpenNotificationSettings) {
                            Text("去开启", fontSize = 12.sp)
                        }
                    }
                }
            }
        }
        if (BackgroundKeep.showHomeCard(batteryExempt, liveSessionCount)) {
            // A live socket is only half the promise: once the screen is off,
            // the system's battery saver may hold back its network. The card
            // names the consequence and the one switch that lifts it; it is
            // absent when there is no session to protect or the app is already
            // exempt.
            Surface(
                color = MaterialTheme.colorScheme.surface,
                shape = RoundedCornerShape(12.dp),
                modifier = Modifier
                    .fillMaxWidth()
                    .border(
                        1.dp,
                        Color(0xFFF0C36B).copy(alpha = 0.45f),
                        RoundedCornerShape(12.dp),
                    ),
            ) {
                Column(Modifier.padding(horizontal = 14.dp, vertical = 12.dp)) {
                    Text("后台连接可能被系统限制", color = MaterialTheme.colorScheme.onSurface)
                    Text(
                        "锁屏或切到后台后，系统省电可能限制网络、回收进程，导致会话掉线。" +
                            "把 moLink 加入电池优化白名单可以避免。",
                        fontSize = 12.sp,
                        color = MaterialTheme.colorScheme.onSurface.copy(alpha = 0.65f),
                    )
                    Row(
                        modifier = Modifier.fillMaxWidth(),
                        horizontalArrangement = Arrangement.End,
                    ) {
                        TextButton(onClick = onOpenBatterySettings) {
                            Text("去设置", fontSize = 12.sp)
                        }
                    }
                }
            }
        }
        if (recents.isEmpty()) {
            if (sessions.isEmpty()) {
                FirstRunGuide()
            } else {
                Text(
                    "连接过的主机会出现在这里，之后可一键重连或收藏置顶。",
                    fontSize = 13.sp,
                    color = MaterialTheme.colorScheme.onBackground.copy(alpha = 0.5f),
                )
            }
        } else {
            val pinned = recents.count { it.favorite }
            Row(verticalAlignment = Alignment.CenterVertically) {
                Text(
                    "最近连接",
                    modifier = Modifier.weight(1f),
                    fontSize = 13.sp,
                    color = MaterialTheme.colorScheme.onBackground.copy(alpha = 0.6f),
                )
                // Pinning is invisible until it does something: say what the
                // star did the first time one is set, instead of leaving the
                // list reordered for no stated reason.
                if (pinned > 0) {
                    Text(
                        "$pinned 个收藏置顶",
                        fontSize = 12.sp,
                        color = Color(0xFF5EEAD4).copy(alpha = 0.8f),
                    )
                }
                // With two or more entries the only way to tidy the list used
                // to be the small bin on each row; a phone user deleting five
                // hosts taps five times. One entry keeps just the bin: a
                // "clear" beside a single row is noise.
                if (recents.size > 1) {
                    Text(
                        "清空",
                        modifier = Modifier
                            .clip(RoundedCornerShape(8.dp))
                            .clickable { confirmClearRecents = true }
                            .padding(horizontal = 10.dp, vertical = 6.dp),
                        fontSize = 12.sp,
                        color = MaterialTheme.colorScheme.onBackground.copy(alpha = 0.55f),
                    )
                }
            }
            // A plain Column, not a LazyColumn: the home page is itself a
            // vertical scroller, and nesting a lazy list inside it would hand
            // it an infinite height constraint.
            Column(verticalArrangement = Arrangement.spacedBy(8.dp)) {
                recents.forEach { host ->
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
                                // A host remembered by its address already shows
                                // it on the first line; repeating the same string
                                // under it just wastes the card, so the second
                                // line carries when it was last used instead.
                                val subtitle = if (host.label != host.address) {
                                    host.address
                                } else {
                                    recencyLabel(host.lastUsed)
                                }
                                if (subtitle != null) {
                                    Text(
                                        subtitle,
                                        fontSize = 12.sp,
                                        color = MaterialTheme.colorScheme.onSurface.copy(alpha = 0.55f),
                                    )
                                }
                            }
                            // A pinned host sorts above the rest, so the star is
                            // both the control and the reason the row moved.
                            IconButton(
                                onClick = { onToggleFavorite(host) },
                                modifier = Modifier.size(34.dp),
                            ) {
                                Icon(
                                    if (host.favorite) Icons.Filled.Star else Icons.Filled.StarBorder,
                                    contentDescription = if (host.favorite) "取消收藏" else "收藏",
                                    tint = if (host.favorite) {
                                        Color(0xFF5EEAD4)
                                    } else {
                                        MaterialTheme.colorScheme.onSurface.copy(alpha = 0.4f)
                                    },
                                    modifier = Modifier.size(18.dp),
                                )
                            }
                            IconButton(
                                onClick = { onForget(host) },
                                modifier = Modifier.size(34.dp),
                            ) {
                                Icon(
                                    Icons.Filled.Delete,
                                    contentDescription = "移除",
                                    tint = MaterialTheme.colorScheme.onSurface.copy(alpha = 0.45f),
                                    modifier = Modifier.size(18.dp),
                                )
                            }
                            TextButton(onClick = { onConnect(host) }) { Text("连接") }
                        }
                    }
                }
            }
        }

        // The launch restore is the only thing the app does without being
        // asked, so it gets a visible switch instead of a hidden default.
        Surface(
            color = MaterialTheme.colorScheme.surface,
            shape = RoundedCornerShape(12.dp),
            modifier = Modifier
                .fillMaxWidth()
                .border(1.dp, MaterialTheme.colorScheme.outline, RoundedCornerShape(12.dp)),
        ) {
            Row(
                modifier = Modifier.padding(horizontal = 14.dp, vertical = 10.dp),
                verticalAlignment = Alignment.CenterVertically,
            ) {
                Column(Modifier.weight(1f)) {
                    Text(
                        "启动时自动恢复上次会话",
                        fontSize = 14.sp,
                        color = MaterialTheme.colorScheme.onSurface,
                    )
                    Text(
                        if (autoRestore) {
                            "关闭后下次启动停在首页，最近连接仍保留。"
                        } else {
                            "已关闭：下次启动停在首页，可手动连接。"
                        },
                        fontSize = 12.sp,
                        color = MaterialTheme.colorScheme.onSurface.copy(alpha = 0.55f),
                    )
                }
                Switch(
                    checked = autoRestore,
                    onCheckedChange = onToggleAutoRestore,
                )
            }
        }
    }

    BoxWithConstraints(
        modifier = Modifier
            .fillMaxSize()
            .statusBarsPadding()
            .navigationBarsPadding()
            .displayCutoutPadding(),
    ) {
        val twoPane = HomeLayout.twoPane(this.maxWidth.value)
        Column(
            Modifier
                .fillMaxSize()
                // A landscape window is only ~410 dp tall: the portrait padding
                // pushed the second field under the pinned connect button.
                .padding(horizontal = 24.dp, vertical = if (twoPane) 16.dp else 32.dp),
        ) {
            // The title and its gear stay put while the body scrolls: settings
            // is the one control with no other way in.
            HomeHeader(onOpenSettings)
            if (twoPane) {
                // Landscape and tablets: the form keeps the left column at the
                // top, the cards and recents fill the right one, and each
                // column scrolls on its own. A new session must not push the
                // connect button off screen, which is what the single column
                // did at 1080 px height.
                Row(
                    modifier = Modifier
                        .weight(1f)
                        .fillMaxWidth()
                        .padding(top = 16.dp),
                    horizontalArrangement = Arrangement.spacedBy(28.dp),
                ) {
                    Column(
                        modifier = Modifier
                            .weight(HomeLayout.FORM_WEIGHT)
                            .fillMaxHeight(),
                    ) {
                        // Only the fields scroll; the button keeps its place.
                        Column(
                            modifier = Modifier
                                .weight(1f)
                                .fillMaxWidth()
                                .verticalScroll(rememberScrollState()),
                            verticalArrangement = Arrangement.spacedBy(12.dp),
                        ) {
                            formFields()
                        }
                        Box(Modifier.padding(top = 12.dp)) { connectButton() }
                    }
                    Column(
                        modifier = Modifier
                            .weight(HomeLayout.LIST_WEIGHT)
                            .fillMaxHeight()
                            .verticalScroll(rememberScrollState()),
                        verticalArrangement = Arrangement.spacedBy(16.dp),
                        content = listContent,
                    )
                }
            } else {
                // Portrait phone: one column that scrolls, form first.
                Column(
                    modifier = Modifier
                        .weight(1f)
                        .fillMaxWidth()
                        .verticalScroll(rememberScrollState())
                        .padding(top = 16.dp),
                    verticalArrangement = Arrangement.spacedBy(16.dp),
                ) {
                    formFields()
                    connectButton()
                    listContent()
                }
            }
        }
    }

    // Renaming is local: the card and the session toolbar change, and the new
    // name survives a restart through the recent-host list. An empty name
    // means "show the address again", which is the default label.
    renaming?.let { runtime ->
        AlertDialog(
            onDismissRequest = { renaming = null },
            title = { Text("重命名会话") },
            text = {
                Column(verticalArrangement = Arrangement.spacedBy(8.dp)) {
                    OutlinedTextField(
                        value = renameText,
                        onValueChange = { renameText = it },
                        singleLine = true,
                        label = { Text("名称") },
                    )
                    Text(
                        "留空则显示地址 ${runtime.host.address}",
                        fontSize = 12.sp,
                        color = MaterialTheme.colorScheme.onSurface.copy(alpha = 0.55f),
                    )
                }
            },
            confirmButton = {
                TextButton(
                    onClick = {
                        onRenameSession(runtime, renameText)
                        renaming = null
                    },
                ) { Text("保存") }
            },
            dismissButton = {
                TextButton(onClick = { renaming = null }) { Text("取消") }
            },
        )
    }

    // Ending every socket at once is destructive for anything still running
    // (file transfers included), so it asks first.
    if (confirmStopAll) {
        AlertDialog(
            onDismissRequest = { confirmStopAll = false },
            title = { Text("断开全部会话") },
            text = { Text("${sessions.size} 个会话的连接会立即关闭，进行中的文件传输也会停止。") },
            confirmButton = {
                TextButton(
                    onClick = {
                        confirmStopAll = false
                        onStopAllSessions()
                    },
                ) { Text("全部断开", color = Color(0xFFFF8F87)) }
            },
            dismissButton = {
                TextButton(onClick = { confirmStopAll = false }) { Text("取消") }
            },
        )
    }

    if (confirmClearRecents) {
        AlertDialog(
            onDismissRequest = { confirmClearRecents = false },
            title = { Text("清空最近连接") },
            text = {
                Text(
                    com.molink.app.store.clearRecentsNotice(
                        recents.size,
                        recents.count { it.favorite },
                    ),
                )
            },
            confirmButton = {
                TextButton(
                    onClick = {
                        confirmClearRecents = false
                        onClearRecents()
                    },
                ) { Text("清空", color = Color(0xFFFF8F87)) }
            },
            dismissButton = {
                TextButton(onClick = { confirmClearRecents = false }) { Text("取消") }
            },
        )
    }
}

/// App-wide settings: how the picture is placed, whether the host may send a
/// video stream, and whether a file may cross a cellular link. Three switches
/// on one page -- the app has no account, no theme picker and no hidden state,
/// so a longer tree would only hide these.
@Composable
private fun SettingsScreen(
    displayMode: DisplayMode,
    streamDecode: Boolean,
    wifiOnlyTransfers: Boolean,
    pointerMode: PointerMode,
    keepAwake: Boolean,
    batteryExempt: Boolean,
    onOpenBattery: () -> Unit,
    idServer: String,
    trustServerCert: Boolean,
    onDisplayMode: (DisplayMode) -> Unit,
    onStreamDecode: (Boolean) -> Unit,
    onWifiOnlyTransfers: (Boolean) -> Unit,
    onPointerMode: (PointerMode) -> Unit,
    onKeepAwake: (Boolean) -> Unit,
    onIdServer: (String) -> Unit,
    onTrustServerCert: (Boolean) -> Unit,
    onBack: () -> Unit,
) {
    BackHandler(onBack = onBack)
    val context = LocalContext.current
    val version = remember {
        runCatching {
            context.packageManager.getPackageInfo(context.packageName, 0).versionName
        }.getOrNull().orEmpty()
    }
    var editingServer by remember { mutableStateOf(false) }
    var serverText by remember { mutableStateOf(idServer) }
    var serverError by remember { mutableStateOf<String?>(null) }
    Surface(color = MaterialTheme.colorScheme.background, modifier = Modifier.fillMaxSize()) {
        Column(
            modifier = Modifier
                .fillMaxSize()
                .statusBarsPadding()
                .navigationBarsPadding()
                .displayCutoutPadding(),
        ) {
            Row(
                modifier = Modifier
                    .fillMaxWidth()
                    .padding(horizontal = 6.dp, vertical = 6.dp),
                verticalAlignment = Alignment.CenterVertically,
            ) {
                IconButton(onClick = onBack, modifier = Modifier.size(40.dp)) {
                    Icon(
                        Icons.Filled.ArrowBack,
                        contentDescription = "返回",
                        tint = MaterialTheme.colorScheme.onBackground,
                    )
                }
                Text(
                    "设置",
                    fontSize = 18.sp,
                    color = MaterialTheme.colorScheme.onBackground,
                )
            }
            Column(
                modifier = Modifier
                    .fillMaxSize()
                    .verticalScroll(rememberScrollState())
                    .padding(horizontal = 16.dp, vertical = 8.dp),
                verticalArrangement = Arrangement.spacedBy(12.dp),
            ) {
                SettingCard(
                    title = "显示方式",
                    description = if (displayMode == DisplayMode.FILL) {
                        "画面铺满屏幕，保持比例、裁掉边缘，指针位置同步换算。"
                    } else {
                        "画面完整显示，保持比例，四周留黑边。"
                    },
                ) {
                    DisplayMode.entries.forEach { mode ->
                        val selected = mode == displayMode
                        Row(
                            modifier = Modifier
                                .fillMaxWidth()
                                .clickable { onDisplayMode(mode) }
                                .padding(vertical = 10.dp),
                            verticalAlignment = Alignment.CenterVertically,
                        ) {
                            Column(Modifier.weight(1f)) {
                                Text(
                                    mode.label,
                                    fontSize = 14.sp,
                                    color = if (selected) Color(0xFF5EEAD4)
                                    else MaterialTheme.colorScheme.onSurface,
                                )
                                Text(
                                    mode.hint,
                                    fontSize = 12.sp,
                                    color = MaterialTheme.colorScheme.onSurface.copy(alpha = 0.55f),
                                )
                            }
                            if (selected) {
                                Icon(
                                    Icons.Filled.Check,
                                    contentDescription = "已选择",
                                    tint = Color(0xFF5EEAD4),
                                    modifier = Modifier.size(18.dp),
                                )
                            }
                        }
                    }
                }
                SettingCard(
                    title = "触控方式",
                    description = if (pointerMode == PointerMode.TRACKPAD) {
                        "「触控板」：滑动移动指针，轻点单击、长按右键，双指滚动；手指不会挡住目标。"
                    } else {
                        "「直接指针」：手指按在哪里，鼠标就在哪里。"
                    },
                ) {
                    PointerMode.entries.forEach { mode ->
                        val selected = mode == pointerMode
                        Row(
                            modifier = Modifier
                                .fillMaxWidth()
                                .clickable { onPointerMode(mode) }
                                .padding(vertical = 10.dp),
                            verticalAlignment = Alignment.CenterVertically,
                        ) {
                            Column(Modifier.weight(1f)) {
                                Text(
                                    mode.label,
                                    fontSize = 14.sp,
                                    color = if (selected) Color(0xFF5EEAD4)
                                    else MaterialTheme.colorScheme.onSurface,
                                )
                                Text(
                                    mode.hint,
                                    fontSize = 12.sp,
                                    color = MaterialTheme.colorScheme.onSurface.copy(alpha = 0.55f),
                                )
                            }
                            if (selected) {
                                Icon(
                                    Icons.Filled.Check,
                                    contentDescription = "已选择",
                                    tint = Color(0xFF5EEAD4),
                                    modifier = Modifier.size(18.dp),
                                )
                            }
                        }
                    }
                }
                SettingCard(
                    title = "屏幕常亮",
                    description = if (keepAwake) {
                        "会话页面打开时保持屏幕常亮，看着远端画面时手机不会自动熄屏。"
                    } else {
                        "已关闭：会话中也会按系统的熄屏时间自动熄屏。"
                    },
                ) {
                    Row(
                        modifier = Modifier
                            .fillMaxWidth()
                            .padding(vertical = 6.dp),
                        verticalAlignment = Alignment.CenterVertically,
                    ) {
                        Column(Modifier.weight(1f)) {
                            Text(
                                "会话时保持屏幕常亮",
                                fontSize = 14.sp,
                                color = MaterialTheme.colorScheme.onSurface,
                            )
                            Text(
                                if (keepAwake) "会话中不自动熄屏" else "按系统熄屏时间",
                                fontSize = 12.sp,
                                color = MaterialTheme.colorScheme.onSurface.copy(alpha = 0.55f),
                            )
                        }
                        Switch(checked = keepAwake, onCheckedChange = onKeepAwake)
                    }
                }
                // The one setting here that is not the app's own: Android (and
                // each maker's battery manager on top of it) decides whether a
                // background session keeps its network. State it, and open the
                // system switch; there is deliberately no toggle that could
                // disagree with PowerManager.
                SettingCard(
                    title = "后台运行",
                    description = BackgroundKeep.description(batteryExempt),
                ) {
                    Row(
                        modifier = Modifier
                            .fillMaxWidth()
                            .padding(vertical = 6.dp),
                        verticalAlignment = Alignment.CenterVertically,
                    ) {
                        Column(Modifier.weight(1f)) {
                            Text(
                                "电池优化",
                                fontSize = 14.sp,
                                color = MaterialTheme.colorScheme.onSurface,
                            )
                            Text(
                                BackgroundKeep.stateLabel(batteryExempt),
                                fontSize = 12.sp,
                                color = if (batteryExempt) {
                                    Color(0xFF5EEAD4).copy(alpha = 0.8f)
                                } else {
                                    Color(0xFFF0C36B).copy(alpha = 0.9f)
                                },
                            )
                        }
                        TextButton(onClick = onOpenBattery) {
                            Text(BackgroundKeep.buttonLabel(batteryExempt), fontSize = 12.sp)
                        }
                    }
                }
                SettingCard(
                    title = "视频解码",
                    description = if (streamDecode) {
                        "用手机硬件解码画面流，流畅但部分机型可能黑屏。「关闭」后只用静态画面更新，" +
                            "画面更稳但明显变慢；下次连接生效。"
                    } else {
                        "已关闭：只用静态画面更新，不请求视频流。画面更稳但明显变慢；下次连接生效。"
                    },
                ) {
                    Row(
                        modifier = Modifier
                            .fillMaxWidth()
                            .padding(vertical = 6.dp),
                        verticalAlignment = Alignment.CenterVertically,
                    ) {
                        Column(Modifier.weight(1f)) {
                            Text(
                                "硬件解码画面流",
                                fontSize = 14.sp,
                                color = MaterialTheme.colorScheme.onSurface,
                            )
                            Text(
                                if (streamDecode) "开启" else "已关闭",
                                fontSize = 12.sp,
                                color = MaterialTheme.colorScheme.onSurface.copy(alpha = 0.55f),
                            )
                        }
                        Switch(checked = streamDecode, onCheckedChange = onStreamDecode)
                    }
                }
                SettingCard(
                    title = "网络",
                    description = if (wifiOnlyTransfers) {
                        "已开启：移动网络下不能上传或下载文件，切到 Wi-Fi 后自动恢复。"
                    } else {
                        "开启后只在 Wi-Fi/以太网下传输文件，避免移动流量。"
                    },
                ) {
                    Row(
                        modifier = Modifier
                            .fillMaxWidth()
                            .padding(vertical = 6.dp),
                        verticalAlignment = Alignment.CenterVertically,
                    ) {
                        Column(Modifier.weight(1f)) {
                            Text(
                                "仅 Wi-Fi 传文件",
                                fontSize = 14.sp,
                                color = MaterialTheme.colorScheme.onSurface,
                            )
                            Text(
                                if (wifiOnlyTransfers) "移动网络下会拒绝传输" else "允许在任何网络下传输",
                                fontSize = 12.sp,
                                color = MaterialTheme.colorScheme.onSurface.copy(alpha = 0.55f),
                            )
                        }
                        Switch(checked = wifiOnlyTransfers, onCheckedChange = onWifiOnlyTransfers)
                    }
                }
                SettingCard(
                    title = "设备 ID 服务器",
                    description = "按设备 ID 连接时用它把 ID 换成当天的地址。留空使用内置目录；" +
                        "自建目录可填 http:// 或 https:// 地址，直连只在建连时发生，不通媒体。",
                ) {
                    Row(
                        modifier = Modifier
                            .fillMaxWidth()
                            .padding(vertical = 6.dp),
                        verticalAlignment = Alignment.CenterVertically,
                    ) {
                        Column(Modifier.weight(1f)) {
                            Text(
                                if (idServer.isBlank()) "内置目录" else "自定义目录",
                                fontSize = 14.sp,
                                color = MaterialTheme.colorScheme.onSurface,
                            )
                            Text(
                                if (idServer.isBlank()) DirectoryLookup.DEFAULT_URL else idServer,
                                fontSize = 12.sp,
                                color = MaterialTheme.colorScheme.onSurface.copy(alpha = 0.55f),
                            )
                        }
                        TextButton(onClick = {
                            serverText = idServer
                            serverError = null
                            editingServer = true
                        }) { Text("修改", fontSize = 12.sp) }
                    }
                    val customHttps = DirectoryTls.switchAvailable(idServer)
                    Row(
                        modifier = Modifier
                            .fillMaxWidth()
                            .padding(vertical = 6.dp),
                        verticalAlignment = Alignment.CenterVertically,
                    ) {
                        Column(Modifier.weight(1f)) {
                            Text(
                                "信任自签证书",
                                fontSize = 14.sp,
                                color = MaterialTheme.colorScheme.onSurface,
                            )
                            Text(
                                when {
                                    idServer.isBlank() ->
                                        "只对自定义 https 目录生效；内置目录始终校验证书"
                                    !customHttps && DirectoryTls.isHttps(idServer) ->
                                        "内置目录始终校验证书，这一项不适用"
                                    !customHttps -> "当前是 http:// 地址，不需要证书信任"
                                    trustServerCert -> "已开启：接受该目录的自签名证书"
                                    else -> "自建目录使用自签名证书时打开"
                                },
                                fontSize = 12.sp,
                                color = MaterialTheme.colorScheme.onSurface.copy(alpha = 0.55f),
                            )
                        }
                        Switch(
                            checked = trustServerCert,
                            onCheckedChange = onTrustServerCert,
                            enabled = customHttps,
                        )
                    }
                }
                if (version.isNotEmpty()) {
                    Text(
                        "moLink Android $version",
                        fontSize = 12.sp,
                        color = MaterialTheme.colorScheme.onBackground.copy(alpha = 0.4f),
                        modifier = Modifier.padding(top = 4.dp),
                    )
                }
            }
        }
    }
    if (editingServer) {
        AlertDialog(
            onDismissRequest = { editingServer = false },
            title = { Text("设备 ID 服务器") },
            text = {
                Column(verticalArrangement = Arrangement.spacedBy(8.dp)) {
                    Text(
                        "留空使用内置目录。自建目录请填完整地址，例如 http://192.168.1.10:28430；" +
                            "https 需要服务器证书被系统信任，自签名证书可在上一页打开「信任自签证书」。",
                        fontSize = 12.sp,
                        color = MaterialTheme.colorScheme.onSurface.copy(alpha = 0.65f),
                    )
                    OutlinedTextField(
                        value = serverText,
                        onValueChange = {
                            serverText = it
                            serverError = null
                        },
                        singleLine = true,
                        isError = serverError != null,
                        label = { Text("服务器地址") },
                        modifier = Modifier.fillMaxWidth(),
                    )
                    serverError?.let {
                        Text(it, fontSize = 12.sp, color = MaterialTheme.colorScheme.error)
                    }
                }
            },
            confirmButton = {
                TextButton(onClick = {
                    val value = serverText.trim().trimEnd('/')
                    when {
                        value.isEmpty() -> {
                            onIdServer("")
                            editingServer = false
                        }
                        !DirectoryTls.hasHttpScheme(value) ->
                            serverError = "地址需以 http:// 或 https:// 开头"
                        else -> {
                            onIdServer(value)
                            editingServer = false
                        }
                    }
                }) { Text("保存") }
            },
            dismissButton = {
                TextButton(onClick = { editingServer = false }) { Text("取消") }
            },
        )
    }
}

/// A titled card, the same 12 dp / 1 dp line shape the home page uses.
@Composable
private fun SettingCard(
    title: String,
    description: String,
    content: @Composable () -> Unit,
) {
    Surface(
        color = MaterialTheme.colorScheme.surface,
        shape = RoundedCornerShape(12.dp),
        modifier = Modifier
            .fillMaxWidth()
            .border(1.dp, MaterialTheme.colorScheme.outline, RoundedCornerShape(12.dp)),
    ) {
        Column(modifier = Modifier.padding(horizontal = 14.dp, vertical = 12.dp)) {
            Text(title, fontSize = 15.sp, color = MaterialTheme.colorScheme.onSurface)
            Text(
                description,
                fontSize = 12.sp,
                color = MaterialTheme.colorScheme.onSurface.copy(alpha = 0.55f),
                modifier = Modifier.padding(top = 2.dp, bottom = 6.dp),
            )
            content()
        }
    }
}

/// Battery optimisation is per-package system state, not an app preference.
/// A composition that read it once would keep saying "may be limited" after
/// the user allowed it and came back, so the callers re-read it on ON_RESUME.
private fun ignoringBatteryOptimizations(context: Context): Boolean {
    val power = context.getSystemService(Context.POWER_SERVICE) as? PowerManager ?: return false
    return power.isIgnoringBatteryOptimizations(context.packageName)
}

/// The Activity hosting a (possibly wrapped) Compose context.
private fun Context.activityOrNull(): Activity? {
    var current: Context? = this
    while (current is ContextWrapper) {
        if (current is Activity) return current
        current = current.baseContext
    }
    return null
}

/// Opens the system's "don't optimise" request for this package. A ROM
/// without the per-package dialog still has the optimisation list, so that
/// page is the fallback instead of a dead button.
private fun openBatteryOptimizationSettings(activity: Activity) {
    val direct = Intent(
        Settings.ACTION_REQUEST_IGNORE_BATTERY_OPTIMIZATIONS,
        Uri.parse("package:${activity.packageName}"),
    )
    val opened = runCatching { activity.startActivity(direct) }.isSuccess
    if (!opened) {
        runCatching {
            activity.startActivity(Intent(Settings.ACTION_IGNORE_BATTERY_OPTIMIZATION_SETTINGS))
        }
    }
    android.util.Log.i("MolinkSettings", "battery optimisations opened=$opened")
}

/// The picture occupies the largest centred rectangle with the host's aspect
/// ratio; the bars around it are letterboxing, not part of the remote screen.
/// In 铺满 mode it covers the screen instead and the overflow is cropped. The
/// same rectangle maps touches, so a tap lands where it looks either way.
private fun pictureRect(
    viewW: Float,
    viewH: Float,
    imageW: Int,
    imageH: Int,
    fill: Boolean = false,
): RectF? {
    val box = PictureGeometry.rect(viewW, viewH, imageW, imageH, fill) ?: return null
    return RectF(box.left, box.top, box.right, box.bottom)
}

/// The picture as the user currently sees it: the aspect-fit rectangle scaled
/// about its centre and panned. Zoom and pan are a local view state -- the
/// host keeps sending its full picture and only pointer positions travel
/// back through the inverse of this transform.
private data class PictureView(val base: RectF?, val zoom: Float, val pan: Offset) {
    private val scale: Float get() = if (zoom <= 0f) 1f else zoom

    /// The rectangle the picture is drawn into right now.
    val rect: RectF?
        get() {
            val b = base ?: return null
            val halfW = b.width() * scale / 2f
            val halfH = b.height() * scale / 2f
            val cx = b.centerX() + pan.x
            val cy = b.centerY() + pan.y
            return RectF(cx - halfW, cy - halfH, cx + halfW, cy + halfH)
        }
}

/// Keeps the zoomed picture covering the aspect-fit rectangle: the scaled
/// image can move at most until its edge meets the base edge, so a pan never
/// exposes blank space or floats the picture away from the screen centre.
private fun clampPan(pan: Offset, zoom: Float, base: RectF?): Offset {
    if (base == null || zoom <= 1.0001f) return Offset.Zero
    val maxX = base.width() * (zoom - 1f) / 2f
    val maxY = base.height() * (zoom - 1f) / 2f
    return Offset(pan.x.coerceIn(-maxX, maxX), pan.y.coerceIn(-maxY, maxY))
}

/// Screen position to picture position, through the current zoom/pan. Returns
/// null when the point is outside the visible picture (the letterbox).
private fun picturePoint(position: Offset, view: PictureView): Pair<Double, Double>? {
    val rect = view.rect ?: return null
    if (!rect.contains(position.x, position.y)) return null
    return normalized(position, rect)
}

/// A physical mouse (OTG or Bluetooth) is a different device from a finger.
/// Android sends its hover motion, wheel and non-primary buttons as generic
/// motion events, which the touch gesture never sees; this turns them into the
/// host's `move` / `wheel` / `button` messages. The primary button arrives as
/// a normal touch stream and deliberately stays with the gesture path, so a
/// left-button drag keeps the pointer capture and edge clamp it already has.
private class MouseDriver(private val connection: MolinkConnection) {
    private val wheel = MouseWheel()
    private val held = mutableSetOf<Int>()
    private var lastHoverLogAt = 0L

    fun handle(event: android.view.MotionEvent, view: PictureView): Boolean {
        val point = picturePoint(Offset(event.x, event.y), view)
        return when (event.actionMasked) {
            android.view.MotionEvent.ACTION_HOVER_MOVE -> {
                // The letterbox bars and the toolbar are not part of the
                // remote screen; a pointer moving there has nowhere to go.
                if (point == null) return false
                connection.sendMove(point.first, point.second)
                val now = SystemClock.uptimeMillis()
                if (now - lastHoverLogAt > 400) {
                    lastHoverLogAt = now
                    android.util.Log.i(
                        "MolinkInput",
                        "mouse hover %.4f,%.4f".format(point.first, point.second),
                    )
                }
                true
            }
            android.view.MotionEvent.ACTION_SCROLL -> {
                if (point == null) return false
                val notches = wheel.take(
                    event.getAxisValue(android.view.MotionEvent.AXIS_HSCROLL),
                    event.getAxisValue(android.view.MotionEvent.AXIS_VSCROLL),
                )
                if (!notches.empty) {
                    connection.sendWheel(notches.dx, notches.dy)
                    android.util.Log.i(
                        "MolinkInput",
                        "mouse wheel dx=${notches.dx} dy=${notches.dy}",
                    )
                }
                true
            }
            android.view.MotionEvent.ACTION_BUTTON_PRESS -> {
                val button = MouseButtons.hostButton(event.actionButton) ?: return false
                if (point == null) {
                    // The click landed on a bar or the toolbar; nothing to
                    // send, but the release must still be swallowed below.
                    return true
                }
                if (held.add(button)) {
                    connection.sendPress(point.first, point.second, button)
                    android.util.Log.i(
                        "MolinkInput",
                        "mouse button=$button down %.4f,%.4f".format(point.first, point.second),
                    )
                }
                true
            }
            android.view.MotionEvent.ACTION_BUTTON_RELEASE -> {
                val button = MouseButtons.hostButton(event.actionButton) ?: return false
                if (held.remove(button)) {
                    connection.sendRelease(button)
                    android.util.Log.i("MolinkInput", "mouse button=$button up")
                }
                true
            }
            else -> false
        }
    }

    /// Leaving the page with a button still down would keep the host holding
    /// it: a right-click menu would stay open and a middle-button paste would
    /// never finish.
    fun releaseAll() {
        held.toList().forEach { connection.sendRelease(it) }
        held.clear()
    }
}

/// Two points define a span; more fingers are unsupported by the gesture and
/// reduced to their bounding extent.
private fun spanOf(points: List<androidx.compose.ui.input.pointer.PointerInputChange>): Float {
    if (points.size < 2) return 0f
    val cx = points.sumOf { it.position.x.toDouble() } / points.size
    val cy = points.sumOf { it.position.y.toDouble() } / points.size
    return (points.sumOf {
        Math.hypot((it.position.x - cx).toDouble(), (it.position.y - cy).toDouble())
    } / points.size * 2.0).toFloat()
}

private fun centroidOf(points: List<androidx.compose.ui.input.pointer.PointerInputChange>): Offset =
    Offset(
        points.sumOf { it.position.x.toDouble() }.toFloat() / points.size,
        points.sumOf { it.position.y.toDouble() }.toFloat() / points.size,
    )

/// The paper the gesture rules are written on, all in dp so a phone's density
/// does not change how far a finger must travel.
private const val SCROLL_STEP_DP = 14f
private const val GESTURE_SLOP_DP = 8f
private const val DOUBLE_TAP_SLOP_DP = 32f
private const val MAX_ZOOM = 6f
private const val LONG_PRESS_MS = 520L
private const val DOUBLE_TAP_MS = 300L
/// How long the session may go without a new picture before the overlay says
/// the host's sampling is too slow. Only a real picture frame resets it; empty
/// "nothing new" heartbeats do not.
private const val SLOW_FRAME_WATERMARK_MS = 5_000L
private const val SLOW_FRAME_WATERMARK_TEXT = "对方采样性能过低，建议降低画质或帧率"
/// The watermark polls the picture clock a few times per second so a new
/// frame clears it immediately while only this small overlay recomposes.
private const val WATERMARK_POLL_MS = 250L
private const val INTENT_NONE = 0
private const val INTENT_ZOOM = 1
private const val INTENT_PAN = 2
private const val INTENT_SCROLL = 3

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
private fun SlowFrameWatermark(
    connection: MolinkConnection,
    visible: Boolean,
    modifier: Modifier = Modifier,
) {
    var show by remember { mutableStateOf(false) }
    LaunchedEffect(visible) {
        if (!visible) {
            show = false
            return@LaunchedEffect
        }
        while (true) {
            val at = connection.lastPictureAt()
            val slow = at > 0L &&
                SystemClock.elapsedRealtime() - at >= SLOW_FRAME_WATERMARK_MS
            if (show != slow) show = slow
            delay(WATERMARK_POLL_MS)
        }
    }
    if (!visible || !show) return
    Text(
        SLOW_FRAME_WATERMARK_TEXT,
        color = Color(0xE6FFFFFF),
        fontSize = 13.sp,
        textAlign = TextAlign.Center,
        modifier = modifier
            .padding(horizontal = 24.dp)
            .background(Color(0x99000000), RoundedCornerShape(8.dp))
            .padding(horizontal = 12.dp, vertical = 6.dp),
    )
}

@Composable
private fun SessionScreen(
    host: Host,
    connection: MolinkConnection,
    snapshot: SessionSnapshot,
    /// Every live session in the app. With more than one, the toolbar's host
    /// name becomes the switcher: changing page is all it takes, because each
    /// session already owns its socket.
    sessions: List<SessionRuntime>,
    displayMode: DisplayMode,
    pointerMode: PointerMode,
    /// Both are also offered inside the 画面 panel: a picture that turns out
    /// too small (or a cursor that keeps hiding under the finger) is noticed
    /// while looking at the remote screen, not on a settings page two pages
    /// away.
    onDisplayMode: (DisplayMode) -> Unit,
    onPointerMode: (PointerMode) -> Unit,
    keepAwake: Boolean,
    /// A transfer result asked for this host's file browser; the page opens it
    /// once and clears the request through [onOpenFilesConsumed].
    openFilesOnEntry: Boolean,
    onOpenFilesConsumed: () -> Unit,
    onHide: () -> Unit,
    /// The user typed the code shown on the host's screen (idle lock, or a
    /// phone that could not read the host's local token).
    onSubmitCode: (String) -> Unit,
    /// The user typed the six digits from the host owner's authenticator app.
    onSubmitTotp: (String) -> Unit,
    onDisconnect: () -> Unit,
    onSwitchSession: (String) -> Unit,
) {
    var toolbarVisible by remember { mutableStateOf(true) }
    // 「只看不控」: the host still allows input, but this phone stops sending
    // any -- a presentation, a shared screen, or a child at the controls. It
    // is local to the session and dies with the page: the next visit starts
    // from the host's own policy, never from a switch someone forgot.
    var viewOnly by remember(host.address) { mutableStateOf(false) }
    // Credential failures get a code box instead of a dead end: the host's own
    // screen is the only place the code lives, and sending the user back to
    // the home page to retype the address loses the session's place.
    var codePrompt by remember { mutableStateOf(false) }
    var codeDraft by remember { mutableStateOf("") }
    fun submitDraftCode() {
        val value = codeDraft.trim()
        if (value.isEmpty()) return
        onSubmitCode(value)
        codePrompt = false
    }
    // The second factor has its own box: it is six digits from the host
    // owner's authenticator app, not the code printed on the host screen.
    var totpPrompt by remember { mutableStateOf(false) }
    var totpDraft by remember { mutableStateOf("") }
    fun submitDraftTotp() {
        val value = TotpCode.normalize(totpDraft)
        if (!TotpCode.ready(value)) return
        onSubmitTotp(value)
        totpDraft = ""
        totpPrompt = false
    }
    // The file and quality panels are modal over the picture; they are opened
    // from the toolbar and never from a tap on the remote screen.
    var filesOpen by remember { mutableStateOf(false) }
    // A transfer result lands here on its file browser. Opening the panel from
    // the notification path is the same state change the toolbar icon makes.
    LaunchedEffect(openFilesOnEntry) {
        if (openFilesOnEntry) {
            filesOpen = true
            onOpenFilesConsumed()
        }
    }
    // While this page's browser is on screen, finished transfers are already
    // visible as rows and need no shade notice. Published for the registry,
    // which watches the socket rather than the page.
    val sessionApp = LocalContext.current.applicationContext as? MoLinkApplication
    DisposableEffect(sessionApp, filesOpen, host.address) {
        if (filesOpen) sessionApp?.openFilesAddress = host.address
        onDispose {
            if (sessionApp?.openFilesAddress == host.address) sessionApp?.openFilesAddress = null
        }
    }
    var qualityOpen by remember { mutableStateOf(false) }
    var keysOpen by remember { mutableStateOf(false) }
    var clipboardOpen by remember { mutableStateOf(false) }
    // The detail page is reached from the 画面 panel (a row, not another
    // toolbar icon: eight icons leave no room for the host name).
    var infoOpen by remember { mutableStateOf(false) }
    // The session switcher rides on the toolbar's host name: with one session
    // the name is just a name, with two or more it is the way to reach the
    // other picture without a trip through the home page.
    var sessionsOpen by remember { mutableStateOf(false) }
    // The connection belongs to the app (see SessionRuntime): this page only
    // shows it. Leaving the page detaches the video surface but keeps the
    // socket, so the home page can come back without a reconnect.
    val appContext = LocalContext.current.applicationContext
    // The last picture this host showed us, kept in the cache: the session
    // page paints it while the surface re-attaches, so returning to the page
    // never flashes a black screen.
    var lastFrame by remember { mutableStateOf<ImageBitmap?>(null) }
    LaunchedEffect(host.address) {
        val saved = withContext(Dispatchers.IO) { snapshot.load() }
        if (saved != null) lastFrame = saved.asImageBitmap()
    }
    val connectionState by connection.state.collectAsState()
    val stats by connection.stats.collectAsState()
    val quality by connection.quality.collectAsState()
    val displays by connection.displays.collectAsState()
    val clipboard by connection.clipboard.collectAsState()
    // A failed session that the app is quietly re-probing says so here too:
    // the page's failure view must not look like a dead end waiting for a tap.
    val recovery by connection.recovery.collectAsState()
    val audio by connection.audio.collectAsState()
    val connectedAt by connection.connectedAt.collectAsState()
    // The tile picture is painted on the socket thread, so its frame counter
    // arrives as a flow and is mirrored into Compose state on this thread; the
    // canvas reads that inside the draw scope, which invalidates the draw
    // without recomposing the page.
    var tileVersion by remember { mutableIntStateOf(0) }
    LaunchedEffect(connection) {
        connection.renderer.version.collect { tileVersion = it.toInt() }
    }
    // The host only encodes frames for a viewer that says it is looking.
    // Tie that lease to this page being resumed: the home page, another app
    // or the lock screen ends it, and coming back renews it before the
    // re-attached surface asks for its keyframe. A hidden session keeps its
    // socket, its last picture and its place in the list, but stops costing
    // the host a capture/encode per tick.
    val lifecycleOwner = LocalLifecycleOwner.current
    // A host that only sends tiles paints into `renderer`'s bitmap and never
    // touches the video surface, so the texture readback below cannot see it
    // and the home card stayed on the placeholder icon. Scale the tile picture
    // instead: same five-second cadence, plus one last copy when the page
    // pauses or leaves. A live stream picture always wins the card.
    fun captureTilePreview(reason: String) {
        if (stats.streamPainted > 0L) return
        val picture = connection.renderer.preview(SessionSnapshot.PREVIEW_WIDTH) ?: return
        android.util.Log.i("MolinkSession", "tile preview ($reason) ${picture.width}x${picture.height}")
        snapshot.savePreview(picture)
    }
    LaunchedEffect(lifecycleOwner, connection) {
        while (true) {
            delay(5_000)
            if (lifecycleOwner.lifecycle.currentState.isAtLeast(Lifecycle.State.RESUMED)) {
                captureTilePreview("periodic")
            }
        }
    }
    DisposableEffect(lifecycleOwner, connection) {
        val observer = LifecycleEventObserver { _, event ->
            when (event) {
                Lifecycle.Event.ON_RESUME -> {
                    connection.setWatching(true)
                    // The host's sound follows the picture: both stop when the
                    // session page is no longer looked at, and both come back
                    // on resume without a reconnect.
                    connection.setListening(true)
                }
                Lifecycle.Event.ON_PAUSE, Lifecycle.Event.ON_STOP -> {
                    connection.setWatching(false)
                    connection.setListening(false)
                    captureTilePreview("paused")
                }
                else -> Unit
            }
        }
        lifecycleOwner.lifecycle.addObserver(observer)
        val resumed = lifecycleOwner.lifecycle.currentState.isAtLeast(Lifecycle.State.RESUMED)
        connection.setWatching(resumed)
        connection.setListening(resumed)
        onDispose {
            lifecycleOwner.lifecycle.removeObserver(observer)
            connection.setWatching(false)
            connection.setListening(false)
            captureTilePreview("left page")
        }
    }
    // Watching a remote desktop is not something the phone's screen timeout
    // understands: it would blank the picture between two clicks. The window
    // flag is tied to this page's composition, so leaving for the home page
    // or the settings hands the display back to the system timeout, and the
    // preference can turn the behaviour off entirely.
    val window = (LocalContext.current as? Activity)?.window
    DisposableEffect(window, keepAwake) {
        if (keepAwake) window?.addFlags(WindowManager.LayoutParams.FLAG_KEEP_SCREEN_ON)
        onDispose { window?.clearFlags(WindowManager.LayoutParams.FLAG_KEEP_SCREEN_ON) }
    }
    // Two-way text clipboard. Writing the host's value into the phone's
    // clipboard needs no permission and no polling: the host pushes every
    // change. Reading the phone's clipboard is an explicit action in the
    // panel, because Android hides it from a background app.
    val clipboardManager = remember(appContext) {
        appContext.getSystemService(ClipboardManager::class.java)
    }
    var autoCopyClipboard by remember { mutableStateOf(true) }
    LaunchedEffect(clipboard.revision) {
        val text = clipboard.remoteText
        // revision 0 is the initial empty state, not a host value.
        if (clipboard.revision == 0L || text.isEmpty()) return@LaunchedEffect
        if (!autoCopyClipboard) return@LaunchedEffect
        // Android itself shows a clipboard preview when an app copies, so the
        // screen does not add a second pill on top of it.
        clipboardManager?.setPrimaryClip(ClipData.newPlainText("moLink", text))
    }
    // Modifiers latched in the key strip stay down on the host while the strip
    // is open. Releasing them is the strip's job: a latched Ctrl that outlives
    // the strip turns every later keystroke into a shortcut, so closing the
    // strip, opening the IME or losing the socket lets them go first.
    val heldModifiers = remember { mutableStateListOf<String>() }
    fun releaseHeldModifiers() {
        if (heldModifiers.isEmpty()) return
        heldModifiers.forEach { connection.sendKey(it, false) }
        heldModifiers.clear()
    }
    LaunchedEffect(connectionState) {
        if (connectionState !is ConnectionState.Connected) heldModifiers.clear()
    }
    // The picture size: the decoder's output once a stream decodes, otherwise
    // the welcome's screen size, so the SurfaceView exists before the first
    // frame and a tap maps to the right rectangle from the start.
    val sessionScreen = (connectionState as? ConnectionState.Connected)?.session
    // What this session may do. The welcome grants it: a host set to 「仅查看」
    // shows the picture and sound but refuses input, files and the clipboard,
    // so those controls are hidden rather than left to answer `forbidden`.
    val caps = sessionScreen?.caps ?: SessionCaps.all
    // The switch and the host's policy are separate reasons not to send
    // input; the effect of both is the same on this page.
    val viewOnlyActive = caps.viewOnly || viewOnly
    // The toggle has nothing to hold on to once the welcome says the host
    // refuses input; clear it so a later reconnect does not resurrect it.
    LaunchedEffect(caps.viewOnly) {
        if (caps.viewOnly) viewOnly = false
    }

    // A host that narrows the session (or a reconnect to another policy) must
    // not leave a panel open on a capability it no longer grants.
    LaunchedEffect(caps.input, caps.clipboard, caps.files) {
        if (!caps.input) {
            releaseHeldModifiers()
            keysOpen = false
        }
        if (!caps.clipboard) clipboardOpen = false
        if (!caps.files) filesOpen = false
    }
    // The live picture size comes from the decoder or the welcome. The cached
    // frame is only a stand-in while the session reconnects, so its pixel size
    // drives the placeholder rectangle (same aspect as the host screen) but
    // never the decoder: a surface configured with the snapshot's size would
    // be torn down and rebuilt the moment the welcome arrives.
    val liveWidth = stats.width.takeIf { it > 0 } ?: sessionScreen?.screenWidth ?: 0
    val liveHeight = stats.height.takeIf { it > 0 } ?: sessionScreen?.screenHeight ?: 0
    val pictureWidth = liveWidth.takeIf { it > 0 } ?: lastFrame?.width ?: 0
    val pictureHeight = liveHeight.takeIf { it > 0 } ?: lastFrame?.height ?: 0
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
        is ConnectionState.Reconnecting -> "连接中断，正在重连（第 ${s.attempt} 次）…"
        is ConnectionState.Failed -> s.message
        is ConnectionState.Connected ->
            "已连接 · ${s.session.screenWidth}×${s.session.screenHeight}"
        ConnectionState.Idle -> "未连接"
    }
    // The same countdown the home card shows. The session page is where a
    // user stares after the picture dies, so it must say the app is still
    // working on it instead of leaving only a manual retry.
    val probeNote = recoveryNote(connectionState, recovery)
    val liveStatus = when {
        // A stale fps line while the socket is down would read as "still
        // connected"; the real state is the reconnect message.
        connectionState is ConnectionState.Reconnecting -> status
        connectionState is ConnectionState.Failed -> status
        // The toolbar's own line carries the two numbers a user acts on:
        // the picture the host is sending and how many bits per second it
        // costs. Both read `--` before the welcome or a frame arrives, so a
        // missing figure is never mistaken for a zero.
        connectionState is ConnectionState.Connected || stats.hasPicture ->
            formatLiveStats(liveWidth, liveHeight, stats.kbps)
        else -> status
    }
    // The round trip is only shown while the socket is live: a failure message
    // must not be decorated with a number measured on the socket that just
    // died. Three colours say more than the figure: green is a local/fast
    // link, amber is a distant one, red is a link a tap can feel.
    val latencyMs = if (connectionState is ConnectionState.Connected) stats.latencyMs else null
    val latencyTone = latencyMs?.let {
        when (latencyTier(it)) {
            0 -> Color(0xFF5EEAD4)
            1 -> Color(0xFFFFC66D)
            else -> Color(0xFFFF8F87)
        }
    }
    val statusColor = if (connectionState is ConnectionState.Failed) {
        Color(0xFFFF8F87)
    } else {
        Color(0xFFA8B5C7)
    }
    val statusText = buildAnnotatedString {
        append(liveStatus)
        if (latencyMs != null) {
            append(" · ")
            withStyle(SpanStyle(color = latencyTone!!)) { append("延迟${latencyMs}ms") }
        }
    }
    // The two-row shape gives the status the full width but at 1.3x the
    // ` · 延迟11ms` tail was still the first thing wrapped past the second
    // line, so the figure vanished. There it gets a line of its own.
    val statusTextWrapped = buildAnnotatedString {
        append(liveStatus)
        if (latencyMs != null) {
            append("\n")
            withStyle(SpanStyle(color = latencyTone!!)) { append("延迟${latencyMs}ms") }
        }
    }
    // One snapshot of everything the detail page says, so the page and the
    // copied diagnostics cannot drift from each other. Built from the same
    // state the toolbar draws, so a reconnect or a codec switch is reflected
    // on the next composition.
    val appVersion = remember(appContext) {
        runCatching {
            appContext.packageManager.getPackageInfo(appContext.packageName, 0).versionName
        }.getOrNull().orEmpty()
    }
    val infoStateLabel = when (val s = connectionState) {
        is ConnectionState.Connecting -> "正在连接"
        is ConnectionState.Reconnecting -> "重连中（第 ${s.attempt} 次）"
        is ConnectionState.Failed -> "连接失败"
        is ConnectionState.Connected -> "已连接"
        ConnectionState.Idle -> "未连接"
    }
    val infoFacts = SessionFacts(
        appVersion = appVersion,
        androidLabel = "Android ${Build.VERSION.RELEASE}（SDK ${Build.VERSION.SDK_INT}）",
        phoneModel = "${Build.MANUFACTURER} ${Build.MODEL}".trim(),
        hostName = host.label,
        address = host.address,
        deviceId = DeviceId.normalize(host.address)?.let { DeviceId.display(it) } ?: "",
        stateLabel = infoStateLabel,
        uptimeSeconds = connectedAt
            ?.let { ((SystemClock.elapsedRealtime() - it) / 1000).coerceAtLeast(0) }
            ?: -1,
        sessionCount = sessions.size,
        sessionLimit = MAX_SESSIONS,
        screenWidth = liveWidth,
        screenHeight = liveHeight,
        displayLabel = displays.currentDisplay()?.label().orEmpty(),
        displayIndex = displays.current
            .coerceIn(0, (displays.displays.size - 1).coerceAtLeast(0)),
        displayCount = displays.displays.size.coerceAtLeast(1),
        codec = stats.codec,
        fps = stats.fps,
        kbps = stats.kbps,
        latencyMs = if (connectionState is ConnectionState.Connected) stats.latencyMs else null,
        network = quality.network.label,
        tier = quality.tier.label,
        applied = quality.applied?.let { applied ->
            // No codec here: the acknowledgement is taken before the host's
            // encoder switch finishes and still says `tiles` while the 解码 row
            // above already shows the live decoder. One of them must win, and
            // the live one is the picture the user is looking at.
            listOf(
                presetLabel(applied.preset),
                if (applied.fps > 0) "${applied.fps}fps" else "",
            ).filter { it.isNotBlank() }.joinToString(" ")
        }.orEmpty(),
        hostService = sessionScreen?.service.orEmpty(),
        hostVersion = sessionScreen?.version.orEmpty(),
        captureBackend = sessionScreen?.captureBackend.orEmpty(),
        tileCodec = sessionScreen?.tileCodec.orEmpty(),
        push = sessionScreen?.pushSupported == true,
        streamCodecs = sessionScreen?.streamCodecs ?: emptyList(),
    )
    // The IME is opened only by the toolbar button or the keyboard handle; a
    // tap on the picture is a mouse event and never raises it. The host has no
    // "editable field took focus" message yet, so the toolbar is the entry
    // point until that protocol event exists.
    val keyboard = LocalSoftwareKeyboardController.current
    val keyboardFocus = remember { FocusRequester() }
    val focusManager = LocalFocusManager.current
    val imeVisible = WindowInsets.ime.getBottom(LocalDensity.current) > 0
    // A physical keyboard belongs to the remote machine while the picture is
    // what the user is looking at. The activity's key fallback (onKeyDown) only
    // sees the keys nothing local claimed, so this sink is a last resort: a
    // text field, the IME, a dialog and every full-screen panel consume their
    // keys first. Back is never forwarded (see HardwareKeys), so it keeps
    // closing panels and then the session.
    val activity = LocalContext.current as? MainActivity
    val hardwareInputAllowed by rememberUpdatedState(
        connectionState is ConnectionState.Connected && !viewOnlyActive &&
            !infoOpen && !sessionsOpen && !filesOpen && !qualityOpen &&
            !clipboardOpen && !codePrompt && !totpPrompt && !imeVisible,
    )
    DisposableEffect(activity, connection) {
        val sink: (android.view.KeyEvent) -> Boolean = { event ->
            hardwareInputAllowed && connection.sendHardwareKey(event)
        }
        activity?.hardwareKeySink = sink
        onDispose { if (activity?.hardwareKeySink === sink) activity?.hardwareKeySink = null }
    }
    // The remote picture owns the whole screen: while this page is up the
    // status and navigation bars step aside, so the toolbar starts at the very
    // top edge and the gesture bar no longer floats over the picture. A swipe
    // from an edge still shows them for the moment (system behaviour), and
    // leaving for the home page or settings restores them.
    DisposableEffect(activity) {
        val window = activity?.window
        val controller = window?.let { WindowCompat.getInsetsController(it, it.decorView) }
        val previousBehavior = controller?.systemBarsBehavior
        fun hideBars() {
            controller?.hide(WindowInsetsCompat.Type.systemBars())
        }
        if (controller != null) {
            controller.systemBarsBehavior =
                WindowInsetsControllerCompat.BEHAVIOR_SHOW_TRANSIENT_BARS_BY_SWIPE
            hideBars()
        }
        // The notification shade, another app or the lock screen can bring the
        // bars back without this page leaving composition; re-hide on resume.
        val observer = object : LifecycleEventObserver {
            override fun onStateChanged(source: androidx.lifecycle.LifecycleOwner, event: Lifecycle.Event) {
                if (event == Lifecycle.Event.ON_RESUME) hideBars()
            }
        }
        activity?.lifecycle?.addObserver(observer)
        onDispose {
            activity?.lifecycle?.removeObserver(observer)
            if (controller != null) {
                if (previousBehavior != null) controller.systemBarsBehavior = previousBehavior
                controller.show(WindowInsetsCompat.Type.systemBars())
            }
        }
    }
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
    // Entering 只看不控 must not keep the keyboard, the key strip or a latched
    // modifier waiting to fire on the host: the next tap or key would be the
    // one thing the user asked not to send. The clipboard and file panels go
    // with them: both write to the host, and the host's own 仅查看 policy
    // hides the same four entry points.
    LaunchedEffect(viewOnlyActive) {
        if (viewOnlyActive) {
            releaseHeldModifiers()
            keysOpen = false
            clipboardOpen = false
            filesOpen = false
            keyboard?.hide()
            focusManager.clearFocus(force = true)
            gestureHint = if (viewOnly) "只看不控：点击与按键不再发送" else ""
        }
    }
    // Local view state: pinch zooms the picture on this device only, and the
    // pointer mapping uses the same transform, so a tap still lands where it
    // looks. The host never learns that the user zoomed.
    var zoom by remember { mutableStateOf(1f) }
    var pan by remember { mutableStateOf(Offset.Zero) }
    // A new host resolution means a new picture; a stale pixel pan would put
    // it off-centre.
    LaunchedEffect(pictureWidth, pictureHeight) {
        zoom = 1f
        pan = Offset.Zero
    }
    // Double-tap reset: the taps live outside the pointer handler so a
    // recomposition does not forget them.
    val lastTapAt = remember { longArrayOf(0L) }
    val lastTapPos = remember { arrayOf(Offset.Zero) }
    val haptic = LocalHapticFeedback.current
    // The pointer handler must not be restarted when the IME opens (that would
    // cancel a drag in progress); it reads the current value instead.
    val imeVisibleNow by rememberUpdatedState(imeVisible)
    // 触控板 mode keeps a cursor in picture coordinates (0..1). The finger
    // moves it relatively, so the finger never covers the point it aims at;
    // a tap clicks where the cursor stands and a long press is a right click.
    val trackpadNow by rememberUpdatedState(pointerMode == PointerMode.TRACKPAD)
    // The pointer handler keeps running while read-only so two-finger zoom
    // (a local view change) still works; every send is gated instead.
    val viewOnlyNow by rememberUpdatedState(viewOnlyActive)
    var cursor by remember(host.address) { mutableStateOf(Offset(0.5f, 0.5f)) }

    LaunchedEffect(imeRequest) {
        if (imeRequest > 0 && !imeVisible) {
            keyboardFocus.requestFocus()
            delay(60)
            keyboard?.show()
        }
    }

    // Gesture hints are transient: a "右键点击" pill left on screen would look
    // like part of the remote picture.
    LaunchedEffect(gestureHint) {
        if (gestureHint.isNotEmpty()) {
            delay(1400)
            gestureHint = ""
        }
    }

    // Putting the session away (system back or the toolbar's arrow) is not
    // hanging up: the socket stays open and the home page shows the session so
    // one tap returns to the same picture. Latched modifiers and the keyboard
    // are released first -- a Ctrl that outlives the page would wrap every
    // later keystroke on the host into a shortcut.
    fun hideSession() {
        releaseHeldModifiers()
        keysOpen = false
        if (imeVisible) {
            keyboard?.hide()
            focusManager.clearFocus(force = true)
        }
        gestureHint = ""
        onHide()
    }
    BackHandler(onBack = { hideSession() })
    // Every full-screen page on top of the picture is closed by back before
    // the session is put away: the file browser, 画面, the clipboard panel and
    // the session switcher each cover the whole screen, so Android's back
    // gesture closing the session underneath them loses the folder or the
    // panel the user was reading (and sent them to the home page twice).
    // The detail page sits inside 画面 and therefore closes first; the key
    // strip is not full-screen but releasing it is the same tap as its ✕.
    BackHandler(
        enabled = infoOpen || sessionsOpen || filesOpen || qualityOpen ||
            clipboardOpen || keysOpen,
    ) {
        when (
            sessionBackTarget(
                infoOpen = infoOpen,
                sessionsOpen = sessionsOpen,
                filesOpen = filesOpen,
                qualityOpen = qualityOpen,
                clipboardOpen = clipboardOpen,
                keysOpen = keysOpen,
            )
        ) {
            SessionBackTarget.Info -> infoOpen = false
            SessionBackTarget.Sessions -> sessionsOpen = false
            SessionBackTarget.Files -> filesOpen = false
            SessionBackTarget.Quality -> qualityOpen = false
            SessionBackTarget.Clipboard -> clipboardOpen = false
            SessionBackTarget.KeyStrip -> {
                keysOpen = false
                releaseHeldModifiers()
            }
            SessionBackTarget.Leave -> hideSession()
        }
    }

    // `imePadding` keeps the picture out from under the keyboard: the layout
    // shrinks to the visible area and the aspect-fit rectangle recentres
    // there, instead of the keyboard covering the bottom of the remote screen.
    Box(modifier = Modifier.fillMaxSize().background(Color.Black).imePadding()) {
        // 铺满 mode makes the picture bigger than the window; without this
        // the cropped overflow would paint over the toolbar and the bars.
        BoxWithConstraints(modifier = Modifier.fillMaxSize().clipToBounds()) {
            val density = LocalDensity.current
            // One transform for drawing and for hit-testing: the aspect-fit
            // rectangle in pixels, scaled about its centre and panned. Both
            // the video surface and the tile canvas use it, and the pointer
            // handler inverts it, so a tap lands where it looks at every zoom.
            val base = pictureRect(
                constraints.maxWidth.toFloat(),
                constraints.maxHeight.toFloat(),
                pictureWidth,
                pictureHeight,
                displayMode == DisplayMode.FILL,
            )
            val view = PictureView(base, zoom, pan)
            val viewNow by rememberUpdatedState(view)
            // A physical mouse owns the picture only while the session is what
            // the user is looking at. Its hover, wheel and side buttons arrive
            // as generic motion events; the primary button still comes in as a
            // touch stream and keeps using the gesture below.
            val mouse = remember(connection) { MouseDriver(connection) }
            DisposableEffect(activity, connection) {
                val sink: (android.view.MotionEvent) -> Boolean = { event ->
                    hardwareInputAllowed && mouse.handle(event, viewNow)
                }
                activity?.hardwarePointerSink = sink
                onDispose {
                    if (activity?.hardwarePointerSink === sink) {
                        activity?.hardwarePointerSink = null
                    }
                    mouse.releaseAll()
                }
            }
            // Re-entering the page re-attaches the texture and the new chain
            // starts at the next keyframe. Until the decoder has produced a
            // frame since this page opened, the cached picture stands in --
            // otherwise the texture shows black for the first round trip.
            val streamBaseline = remember { longArrayOf(-1L) }
            if (streamBaseline[0] < 0L) streamBaseline[0] = stats.streamPainted
            val streamActive = stats.streamLive && stats.streamPainted > streamBaseline[0]
            // The video path: MediaCodec paints into this surface, which the
            // window compositor scales into the transformed rectangle. It sits
            // under the Compose canvas, so it is invisible on the tile path.
            if (base != null && base.width() > 0f && base.height() > 0f) {
                // Laid out at the letterboxed size and scaled by a graphics
                // layer, not by resizing the view: a TextureView that changes
                // size re-allocates its buffer and goes black until the
                // producer matches the new size, which a MediaCodec surface
                // never does mid-stream.
                RemoteVideoSurface(
                    connection = connection,
                    snapshot = snapshot,
                    width = liveWidth,
                    height = liveHeight,
                    modifier = Modifier
                        .offset(
                            x = with(density) { base.left.toDp() },
                            y = with(density) { base.top.toDp() },
                        )
                        .size(
                            width = with(density) { base.width().toDp() },
                            height = with(density) { base.height().toDp() },
                        )
                        .graphicsLayer {
                            scaleX = zoom
                            scaleY = zoom
                            translationX = pan.x
                            translationY = pan.y
                        },
                )
            }
            // The tile path: a persistent bitmap blitted into the same
            // rectangle, so the two paths letterbox identically. Hidden as soon
            // as the host moves the session to a stream, or the stale tile
            // picture would draw over the video.
            if (!streamActive) {
                Canvas(modifier = Modifier.fillMaxSize()) {
                    // Reading the mirrored counter here (draw scope) repaints
                    // when a tile lands without a recomposition.
                    tileVersion
                    val rectF = viewNow.rect ?: return@Canvas
                    // A session restored by the system has no decoded picture
                    // yet; the last frame this host showed us stands in until
                    // the live stream paints over it.
                    if (!stats.hasPicture) {
                        lastFrame?.let { frame ->
                            drawImage(
                                image = frame,
                                dstOffset = IntOffset(
                                    rectF.left.roundToInt(),
                                    rectF.top.roundToInt(),
                                ),
                                dstSize = IntSize(
                                    rectF.width().roundToInt(),
                                    rectF.height().roundToInt(),
                                ),
                                filterQuality = FilterQuality.Medium,
                            )
                        }
                    }
                    drawIntoCanvas { canvas ->
                        connection.renderer.draw(canvas.nativeCanvas, rectF)
                    }
                }
            }
            // Direct pointer with the phone gestures on top of it:
            //  - one finger is the remote mouse: press where the finger is,
            //    drag, and lifting is the release (a tap is a click);
            //  - holding still for 520 ms is a right click, the same rule the
            //    web client's touchpad uses;
            //  - two fingers scroll the host (whole wheel notches), or pan the
            //    local picture once it is zoomed;
            //  - pinching scales the local picture only; the host is never told,
            //    and pointer positions are mapped through the same transform.
            Box(
                modifier = Modifier
                    .fillMaxSize()
                    .pointerInput(connection, pictureWidth, pictureHeight, caps.input) {
                        val stepPx = SCROLL_STEP_DP.dp.toPx()
                        val moveSlopPx = 6.dp.toPx()
                        val gestureSlopPx = GESTURE_SLOP_DP.dp.toPx()
                        val doubleTapSlopPx = DOUBLE_TAP_SLOP_DP.dp.toPx()
                        // 只看不控: the gesture still runs (pinch and pan are
                        // local view changes, and a frozen handler would drop
                        // an in-flight drag), but nothing reaches the host.
                        // A button that went down before the toggle still has
                        // to come up, or the host keeps it held forever.
                        var hostPressed = false
                        fun move(x: Double, y: Double) {
                            if (!viewOnlyNow) connection.sendMove(x, y)
                        }
                        fun press(x: Double, y: Double, button: Int) {
                            if (viewOnlyNow) return
                            connection.sendPress(x, y, button)
                            hostPressed = true
                        }
                        fun release(button: Int) {
                            if (!hostPressed && viewOnlyNow) return
                            connection.sendRelease(button)
                            hostPressed = false
                        }
                        fun wheel(dx: Int, dy: Int) {
                            if (!viewOnlyNow) connection.sendWheel(dx, dy)
                        }
                        awaitEachGesture {
                            val down = awaitFirstDown(requireUnconsumed = false)
                            // A mouse always points directly (whatever touch
                            // mode is selected) and has its own right button,
                            // so the touchpad and long-press shortcuts do not
                            // apply to it.
                            val mousePointer = down.type == PointerType.Mouse
                            val trackpad = trackpadNow && !mousePointer
                            val shown = viewNow
                            val downRect = shown.rect ?: return@awaitEachGesture
                            if (!downRect.contains(down.position.x, down.position.y)) {
                                return@awaitEachGesture
                            }
                            if (!caps.input) {
                                gestureHint = "仅查看会话：主机未授予输入权限"
                            }
                            down.consume()
                            // A tap on the picture is a click on the remote
                            // screen; it also dismisses a keyboard covering it.
                            if (imeVisibleNow) {
                                keyboard?.hide()
                                focusManager.clearFocus(force = true)
                            }
                            val now = SystemClock.uptimeMillis()
                            val doubleTap = !trackpad && shown.zoom > 1.001f &&
                                now - lastTapAt[0] < DOUBLE_TAP_MS &&
                                (down.position - lastTapPos[0]).getDistance() < doubleTapSlopPx
                            lastTapAt[0] = now
                            lastTapPos[0] = down.position
                            if (doubleTap) {
                                // The first tap already clicked; this one only
                                // restores the picture and is not sent to the
                                // host.
                                zoom = 1f
                                pan = Offset.Zero
                                gestureHint = "已复原"
                                while (true) {
                                    val event = awaitPointerEvent()
                                    if (event.changes.none { it.pressed }) break
                                    event.changes.forEach { it.consume() }
                                }
                                return@awaitEachGesture
                            }
                            val start = picturePoint(down.position, shown)
                            var last = down.position
                            var moved = false
                            // The press waits for the gesture to prove it is a
                            // mouse gesture: a second finger landing a few
                            // milliseconds later turns the same touch into a
                            // pinch or a two-finger scroll, and a press sent on
                            // the first contact would click the remote desktop
                            // under the user's fingers. It goes out on the first
                            // drag, on the long-press deadline, or with the
                            // release when the finger simply lifts (a tap).
                            var leftDown = false
                            var pressPending = start != null && !trackpad
                            var multi = false
                            var intent = INTENT_NONE
                            var announced = INTENT_NONE
                            var span0 = 0f
                            var centroid0 = Offset.Zero
                            var lastSpan = 0f
                            var lastCentroid = Offset.Zero
                            var accum = Offset.Zero
                            // 触控板: the down itself presses nothing on the
                            // host. A tap clicks where the cursor stands, and
                            // only a swipe longer than the slop moves it.
                            if (start != null && !trackpad) {
                                android.util.Log.i(
                                    "MolinkInput",
                                    "down ${down.position.x.toInt()},${down.position.y.toInt()} " +
                                        "-> ${start.first},${start.second} zoom=${shown.zoom}",
                                )
                            }
                            // A still finger is a right click (the web client's
                            // 520 ms rule). The wait uses the pointer scope's
                            // own timeout: a motionless finger sends no events,
                            // so the deadline has to interrupt the wait rather
                            // than be checked on the next event.
                            val downAt = SystemClock.uptimeMillis()
                            var longPressDone = false
                            try {
                                while (true) {
                                    val stillPossible =
                                        !moved && !multi && !mousePointer &&
                                            (leftDown || pressPending || trackpad) &&
                                            !longPressDone
                                    val remaining = LONG_PRESS_MS - (SystemClock.uptimeMillis() - downAt)
                                    val event = if (stillPossible && remaining > 0) {
                                        withTimeoutOrNull(remaining) { awaitPointerEvent() }
                                    } else {
                                        awaitPointerEvent()
                                    }
                                    if (event == null) {
                                        longPressDone = true
                                        // 触控板: the right click lands where the
                                        // cursor is, not under the finger.
                                        val point = if (trackpad) {
                                            cursor.x.toDouble() to cursor.y.toDouble()
                                        } else {
                                            picturePoint(last, viewNow)
                                        }
                                        if (point != null) {
                                            if (leftDown) {
                                                release(Molk.BUTTON_LEFT)
                                                leftDown = false
                                            }
                                            // A right click never presses the left
                                            // button first: the press that was
                                            // waiting for the drag is dropped.
                                            pressPending = false
                                            press(
                                                point.first, point.second, Molk.BUTTON_RIGHT,
                                            )
                                            release(Molk.BUTTON_RIGHT)
                                            haptic.performHapticFeedback(
                                                HapticFeedbackType.LongPress,
                                            )
                                            gestureHint = "右键点击"
                                            android.util.Log.i(
                                                "MolinkInput",
                                                "long-press right click" +
                                                    if (trackpad) " (触控板)" else "",
                                            )
                                        }
                                        continue
                                    }
                                    val pressed = event.changes.filter { it.pressed }
                                    if (pressed.isEmpty()) break
                                    if (pressed.size == 1) {
                                        val change = pressed[0]
                                        val delta = change.position - last
                                        if (!multi && delta.getDistance() > moveSlopPx) {
                                            moved = true
                                            if (trackpad) {
                                                // Relative movement: the same
                                                // finger travel across the
                                                // picture moves the host pointer
                                                // across the whole screen.
                                                val rectNow = viewNow.rect
                                                if (rectNow != null) {
                                                    val next = TrackpadPointer.step(
                                                        cursor.x, cursor.y,
                                                        delta.x, delta.y,
                                                        rectNow.width(), rectNow.height(),
                                                    )
                                                    if (next.first != cursor.x ||
                                                        next.second != cursor.y
                                                    ) {
                                                        cursor = Offset(next.first, next.second)
                                                        move(
                                                            next.first.toDouble(),
                                                            next.second.toDouble(),
                                                        )
                                                    }
                                                }
                                            } else {
                                                val rectNow = viewNow.rect
                                                if (rectNow != null) {
                                                    val pressFrom = start
                                                    if (pressPending && pressFrom != null) {
                                                        // The gesture is a drag:
                                                        // press where the finger
                                                        // went down, then move.
                                                        press(
                                                            pressFrom.first,
                                                            pressFrom.second,
                                                            Molk.BUTTON_LEFT,
                                                        )
                                                        pressPending = false
                                                        leftDown = true
                                                    }
                                                    val point = normalized(change.position, rectNow)
                                                    move(
                                                        point.first, point.second,
                                                    )
                                                }
                                            }
                                            last = change.position
                                        }
                                        change.consume()
                                        continue
                                    }
                                    if (!multi) {
                                        // A second finger ends the mouse
                                        // gesture: the host must not keep a
                                        // button down while the picture
                                        // scrolls or zooms.
                                        multi = true
                                        moved = true
                                        if (pressPending) {
                                            // The finger that landed first was
                                            // the start of a pinch or a scroll,
                                            // not a click: drop its press.
                                            pressPending = false
                                            android.util.Log.i(
                                                "MolinkInput",
                                                "multi-touch cancelled the pending click",
                                            )
                                        }
                                        if (leftDown) {
                                            release(Molk.BUTTON_LEFT)
                                            leftDown = false
                                        }
                                        span0 = spanOf(pressed)
                                        centroid0 = centroidOf(pressed)
                                        lastSpan = span0
                                        lastCentroid = centroid0
                                        accum = Offset.Zero
                                        intent = INTENT_NONE
                                        pressed.forEach { it.consume() }
                                        continue
                                    }
                                    val centroid = centroidOf(pressed)
                                    val span = spanOf(pressed)
                                    if (intent == INTENT_NONE && span0 > 1f) {
                                        when {
                                            abs(span - span0) / span0 > 0.12f ->
                                                intent = INTENT_ZOOM
                                            (centroid - centroid0).getDistance() >
                                                gestureSlopPx ->
                                                intent = if (zoom > 1.001f) {
                                                    INTENT_PAN
                                                } else {
                                                    INTENT_SCROLL
                                                }
                                        }
                                    }
                                    if (intent != announced) {
                                        announced = intent
                                        android.util.Log.i(
                                            "MolinkInput",
                                            "two-finger " + when (intent) {
                                                INTENT_ZOOM -> "pinch"
                                                INTENT_PAN -> "pan"
                                                else -> "scroll"
                                            },
                                        )
                                    }
                                    when (intent) {
                                        INTENT_ZOOM -> {
                                            if (lastSpan > 1f) {
                                                val next = (zoom * (span / lastSpan))
                                                    .coerceIn(1f, MAX_ZOOM)
                                                val frame = viewNow.base
                                                if (frame != null && next != zoom) {
                                                    // Keep the picture point
                                                    // under the fingers fixed
                                                    // while the scale changes.
                                                    val cx = frame.centerX()
                                                    val cy = frame.centerY()
                                                    val factor = next / zoom
                                                    val anchorX = centroid.x - cx - pan.x
                                                    val anchorY = centroid.y - cy - pan.y
                                                    val moved2 = Offset(
                                                        centroid.x - cx - anchorX * factor,
                                                        centroid.y - cy - anchorY * factor,
                                                    )
                                                    val bounded =
                                                        clampPan(moved2, next, frame)
                                                    zoom = next
                                                    pan = if (next <= 1.001f) {
                                                        Offset.Zero
                                                    } else {
                                                        bounded
                                                    }
                                                    gestureHint = "缩放"
                                                }
                                            }
                                        }
                                        INTENT_PAN -> {
                                            pan = clampPan(
                                                pan + (centroid - lastCentroid),
                                                zoom,
                                                viewNow.base,
                                            )
                                        }
                                        INTENT_SCROLL -> {
                                            accum += centroid - lastCentroid
                                            val nx = (accum.x / stepPx).toInt()
                                            val ny = (accum.y / stepPx).toInt()
                                            if (nx != 0 || ny != 0) {
                                                accum -= Offset(
                                                    nx * stepPx, ny * stepPx,
                                                )
                                                wheel(-nx, -ny)
                                            }
                                        }
                                    }
                                    lastSpan = span
                                    lastCentroid = centroid
                                    pressed.forEach { it.consume() }
                                }
                            } finally {
                                if (leftDown) release(Molk.BUTTON_LEFT)
                                // A tap: the press never had a reason to go out
                                // earlier, so press and release travel together
                                // at the point the finger went down.
                                val tapAt = start
                                if (pressPending && tapAt != null && !trackpad) {
                                    press(
                                        tapAt.first, tapAt.second, Molk.BUTTON_LEFT,
                                    )
                                    release(Molk.BUTTON_LEFT)
                                    android.util.Log.i(
                                        "MolinkInput",
                                        "tap %.5f,%.5f".format(tapAt.first, tapAt.second),
                                    )
                                }
                                // 触控板: lifting without a swipe is the click,
                                // at the cursor the ring is drawn on.
                                if (trackpad && start != null && !moved && !longPressDone) {
                                    press(
                                        cursor.x.toDouble(), cursor.y.toDouble(), Molk.BUTTON_LEFT,
                                    )
                                    release(Molk.BUTTON_LEFT)
                                    android.util.Log.i(
                                        "MolinkInput",
                                        "trackpad click %.4f,%.4f".format(cursor.x, cursor.y),
                                    )
                                }
                                if (multi) {
                                    android.util.Log.i(
                                        "MolinkInput",
                                        "zoom %.2f pan %.1f,%.1f".format(
                                            zoom, pan.x, pan.y,
                                        ),
                                    )
                                }
                            }
                        }
                    },
            )
            // 触控板: a ring shows where the host pointer stands, so the user
            // can aim without covering the target. Reading the cursor inside
            // the draw scope only invalidates the draw, not the composition.
            if (trackpadNow) {
                Canvas(modifier = Modifier.fillMaxSize()) {
                    val rectF = viewNow.rect ?: return@Canvas
                    val px = rectF.left + cursor.x * rectF.width()
                    val py = rectF.top + cursor.y * rectF.height()
                    val at = Offset(px, py)
                    drawCircle(Color(0xB3000000), 9.dp.toPx(), at)
                    drawCircle(Color(0xFF5EEAD4), 6.dp.toPx(), at)
                    drawCircle(Color(0xFF052E28), 2.5.dp.toPx(), at)
                }
            }
            // No new picture for 5 s is a slow host, not a paused session:
            // waiting stays connected and the last frame stays on screen. The
            // watermark sits on the picture only while the host is connected
            // and a picture exists; the next real frame clears it.
            SlowFrameWatermark(
                connection = connection,
                visible = connectionState is ConnectionState.Connected && stats.hasPicture,
                modifier = Modifier.align(Alignment.Center),
            )
        }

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
                if (probeNote != null) {
                    Text(
                        probeNote,
                        color = Color(0xFFA8B5C7),
                        fontSize = 12.sp,
                        lineHeight = 17.sp,
                        textAlign = TextAlign.Center,
                        modifier = Modifier.padding(top = 6.dp),
                    )
                }
                if (connectionState is ConnectionState.Failed) {
                    val failed = connectionState as ConnectionState.Failed
                    Row(
                        horizontalArrangement = Arrangement.spacedBy(4.dp),
                        verticalAlignment = Alignment.CenterVertically,
                    ) {
                        TextButton(onClick = { connection.connect() }) { Text("重新连接") }
                        if (failed.needsCode) {
                            TextButton(
                                onClick = {
                                    codeDraft = ""
                                    codePrompt = true
                                },
                            ) {
                                Text("输入验证码", color = Color(0xFF5EEAD4))
                            }
                        } else if (failed.needsTotp) {
                            TextButton(
                                onClick = {
                                    totpDraft = ""
                                    totpPrompt = true
                                },
                            ) {
                                Text("输入动态码", color = Color(0xFF5EEAD4))
                            }
                        }
                    }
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

        // A picture that stopped updating is not a dead session. Keep the last
        // frame visible and say why it froze: the host switched to a video
        // stream this build cannot decode, or a decoded stream whose capture
        // went quiet (secure desktop, encoder restart) is being repaired with
        // keyframe requests.
        val stalledStream = stats.streamLive && stats.streamPainted > 0L && stats.idlePaintSeconds >= 3
        if (stats.hasPicture && stats.idlePaintSeconds >= 3 &&
            (stats.codec.isEmpty() || stalledStream)
        ) {
            Text(
                when {
                    stalledStream && stats.repairing ->
                        "画面已暂停：主机暂时没有新的帧，正在请求关键帧…"
                    stalledStream -> "画面已暂停：主机长时间没有新的帧，返回首页再进入会话可再请求一次。"
                    else -> "画面已暂停：主机暂时没有新的帧。"
                },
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

        // A reconnect keeps the last picture on screen: a short drop should
        // look like a hiccup, not a dead session. The banner says what is
        // happening and offers a manual retry for a host that stays away.
        if (stats.hasPicture &&
            (connectionState is ConnectionState.Reconnecting || connectionState is ConnectionState.Failed)
        ) {
            Row(
                modifier = Modifier
                    .align(Alignment.BottomCenter)
                    .navigationBarsPadding()
                    .padding(bottom = 44.dp)
                    .background(Color(0xF21E2938), RoundedCornerShape(10.dp))
                    .border(1.dp, Color(0xFF3A4C62), RoundedCornerShape(10.dp))
                    .padding(start = 14.dp, end = 4.dp, top = 4.dp, bottom = 4.dp),
                verticalAlignment = Alignment.CenterVertically,
            ) {
                Column(Modifier.weight(1f, fill = false)) {
                    Text(
                        when (val s = connectionState) {
                            is ConnectionState.Reconnecting -> s.reason
                            is ConnectionState.Failed -> "连接已断开"
                            else -> ""
                        },
                        color = Color(0xFFEEF3FA),
                        fontSize = 12.sp,
                    )
                    // The probe clock rides under the reason so a frozen
                    // picture does not look abandoned: the app is still
                    // dialling the host back on its own.
                    if (probeNote != null) {
                        Text(
                            probeNote,
                            color = Color(0xFFA8B5C7),
                            fontSize = 11.sp,
                            modifier = Modifier.padding(top = 2.dp),
                        )
                    }
                }
                // A locked host will answer the same way however often the
                // client retries; the code is what it is waiting for. A host
                // with two-factor wants the authenticator's six digits after
                // it has accepted that code, so that prompt comes second.
                if ((connectionState as? ConnectionState.Failed)?.needsCode == true) {
                    TextButton(
                        onClick = {
                            codeDraft = ""
                            codePrompt = true
                        },
                    ) {
                        Text("输入验证码", color = Color(0xFF5EEAD4))
                    }
                } else if ((connectionState as? ConnectionState.Failed)?.needsTotp == true) {
                    TextButton(
                        onClick = {
                            totpDraft = ""
                            totpPrompt = true
                        },
                    ) {
                        Text("输入动态码", color = Color(0xFF5EEAD4))
                    }
                } else {
                    TextButton(onClick = { connection.retryNow() }) { Text("立即重连") }
                }
            }
        }

        if (codePrompt) {
            AlertDialog(
                onDismissRequest = { codePrompt = false },
                title = { Text("输入验证码") },
                text = {
                    Column(verticalArrangement = Arrangement.spacedBy(8.dp)) {
                        OutlinedTextField(
                            value = codeDraft,
                            onValueChange = { codeDraft = it.trim() },
                            singleLine = true,
                            label = { Text("主机上显示的验证码") },
                            // A six-digit code is the common case, but a
                            // long-term code is alphanumeric, so the field
                            // keeps the normal keyboard instead of a number
                            // pad that would hide the letters.
                            keyboardOptions = KeyboardOptions(imeAction = ImeAction.Done),
                            keyboardActions = KeyboardActions(onDone = { submitDraftCode() }),
                        )
                        Text(
                            "主机空闲一段时间后会自行锁定，验证码显示在主机屏幕上。",
                            fontSize = 12.sp,
                            color = MaterialTheme.colorScheme.onSurface.copy(alpha = 0.55f),
                        )
                    }
                },
                confirmButton = {
                    TextButton(onClick = { submitDraftCode() }) { Text("连接") }
                },
                dismissButton = {
                    TextButton(onClick = { codePrompt = false }) { Text("取消") }
                },
            )
        }

        if (totpPrompt) {
            AlertDialog(
                onDismissRequest = { totpPrompt = false },
                title = { Text("输入动态码") },
                text = {
                    Column(verticalArrangement = Arrangement.spacedBy(8.dp)) {
                        OutlinedTextField(
                            value = totpDraft,
                            // Only the six digits survive a paste: authenticator
                            // apps show "123 456" and the host accepts nothing
                            // else.
                            onValueChange = { totpDraft = TotpCode.normalize(it) },
                            singleLine = true,
                            label = { Text("验证器上的 6 位数字") },
                            keyboardOptions = KeyboardOptions(
                                keyboardType = KeyboardType.NumberPassword,
                                imeAction = ImeAction.Done,
                            ),
                            keyboardActions = KeyboardActions(onDone = { submitDraftTotp() }),
                        )
                        Text(
                            "打开主机那边绑定的验证器应用，输入当前显示的 6 位数字。数字每 30 秒更新一次，过期后重新输入。",
                            fontSize = 12.sp,
                            color = MaterialTheme.colorScheme.onSurface.copy(alpha = 0.55f),
                        )
                    }
                },
                confirmButton = {
                    TextButton(
                        onClick = { submitDraftTotp() },
                        enabled = TotpCode.ready(totpDraft),
                    ) { Text("连接") }
                },
                dismissButton = {
                    TextButton(onClick = { totpPrompt = false }) { Text("取消") }
                },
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
                if (viewOnlyNow) {
                    // 只看不控: the IME never opens while the switch is on, but
                    // an event already in flight must not deliver text.
                    if (value.text.isEmpty()) {
                        imeStable = IME_SENTINEL
                        imeValue = TextFieldValue(IME_SENTINEL, TextRange(IME_SENTINEL.length))
                    } else {
                        imeStable = value.text
                        imeValue = value
                    }
                } else if (value.composition != null) {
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
                    // 只看不控: no key leaves the phone, not even one from a
                    // field still holding focus.
                    if (viewOnlyNow) return@onPreviewKeyEvent false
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
            BoxWithConstraints(
                modifier = Modifier
                    .align(Alignment.TopCenter)
                    .fillMaxWidth()
                    .background(Color(0xF21E2938))
                    // The session page hides the system bars (see the
                    // DisposableEffect above), so there is no status bar to pad
                    // for; the cutout is still a physical hole and stays.
                    .displayCutoutPadding()
                    .padding(horizontal = 8.dp, vertical = 6.dp),
            ) {
                // On a portrait phone the seven buttons leave the label column
                // about 92 dp: `10.0.2.2:40701` fits at 1.0x, but at 1.3x it
                // drew as `10.0.... :40701` -- the address, the part that tells
                // two hosts apart, was what got clipped, and the latency lost
                // its number too. The two-row shape gives the status the full
                // width and drops the port under the address.
                val labelParts = splitHostLabel(host.label)
                val twoRows = ToolbarLayout.twoRows(
                    widthDp = maxWidth.value,
                    fontScale = LocalDensity.current.fontScale,
                )
                val stackPort = ToolbarLayout.stackLabelPort(twoRows, labelParts.port != null)
                Column {
                    Row(verticalAlignment = Alignment.CenterVertically) {
                        Column(
                            Modifier
                                .weight(1f)
                                .then(
                                    // Only a page with another session to go to makes
                                    // the name tappable; a lone session's title must
                                    // stay inert chrome.
                                    if (sessions.size > 1) {
                                        Modifier.clickable {
                                            sessionsOpen = true
                                            toolbarVisible = true
                                            android.util.Log.i(
                                                "MolinkSession",
                                                "switcher opened: sessions=${sessions.size}",
                                            )
                                        }
                                    } else {
                                        Modifier
                                    },
                                ),
                        ) {
                            // Two hosts on one LAN differ in the last port
                            // digits, so the port is drawn outside the
                            // ellipsizable head and the switcher's affordance
                            // is one glyph, not a "⇄ 3 路" chip that cost
                            // 90 px and turned `10.0.2.2:40701` into
                            // `10.0.2.2:4…`.
                            if (stackPort) {
                                Text(
                                    labelParts.head,
                                    color = Color.White,
                                    fontSize = 14.sp,
                                    maxLines = 1,
                                    overflow = TextOverflow.Ellipsis,
                                )
                            }
                            Row(verticalAlignment = Alignment.CenterVertically) {
                                if (!stackPort) {
                                    Text(
                                        labelParts.head,
                                        color = Color.White,
                                        fontSize = 14.sp,
                                        maxLines = 1,
                                        overflow = TextOverflow.Ellipsis,
                                        modifier = Modifier.weight(1f, fill = false),
                                    )
                                }
                                if (labelParts.port != null) {
                                    Text(
                                        labelParts.port,
                                        color = Color(0xFFEEF3FA),
                                        fontSize = 14.sp,
                                        maxLines = 1,
                                    )
                                }
                                if (sessions.size > 1) {
                                    Spacer(Modifier.width(4.dp))
                                    Text(
                                        "⇄",
                                        color = Color(0xFF5EEAD4),
                                        fontSize = 10.sp,
                                        modifier = Modifier
                                            .background(
                                                Color(0x335EEAD4),
                                                RoundedCornerShape(5.dp),
                                            )
                                            .padding(horizontal = 3.dp),
                                    )
                                }
                                if (viewOnlyActive) {
                                    Spacer(Modifier.width(4.dp))
                                    Text(
                                        "只看不控",
                                        color = Color(0xFF5EEAD4),
                                        fontSize = 10.sp,
                                        modifier = Modifier
                                            .background(
                                                Color(0x335EEAD4),
                                                RoundedCornerShape(5.dp),
                                            )
                                            .padding(horizontal = 3.dp),
                                    )
                                }
                            }
                            if (!twoRows) {
                                Text(
                                    statusText,
                                    color = statusColor,
                                    fontSize = 11.sp,
                                    // The label column beside the buttons is
                                    // narrow; a third line would grow the
                                    // toolbar and cover more of the picture
                                    // for no information.
                                    maxLines = 2,
                                    overflow = TextOverflow.Ellipsis,
                                )
                            }
                        }
                        // Eight icons need a smaller box than Material's 48 dp
                        // default, or the host name loses its column entirely.
                        // —— controls that need a capability the welcome did not grant
                        // are absent rather than dead. The host's 「仅查看」 policy hides
                        // the keyboard, the key strip, the clipboard and the file page;
                        // this page's own 「只看不控」 hides the keyboard and the key
                        // strip as well, because both would send whatever is typed.
                        if (caps.input && !viewOnlyActive) {
                            IconButton(onClick = {
                                if (imeVisibleNow) {
                                    keyboard?.hide()
                                    focusManager.clearFocus(force = true)
                                    gestureHint = ""
                                } else {
                                    // A latched modifier would wrap the IME's text events
                                    // into shortcuts; the strip lets go before the keyboard
                                    // comes up.
                                    releaseHeldModifiers()
                                    keysOpen = false
                                    imeRequest += 1
                                }
                            }, modifier = Modifier.size(36.dp)) {
                                Icon(
                                    Icons.Filled.Keyboard,
                                    contentDescription = if (imeVisibleNow) "收起键盘" else "键盘",
                                    tint = if (imeVisibleNow) Color(0xFF5EEAD4) else Color.White,
                                )
                            }
                        }
                        if (caps.clipboard && !viewOnlyActive) {
                            IconButton(
                                onClick = {
                                    clipboardOpen = true
                                    // The strip's latched modifiers must not wrap the
                                    // panel's IME input into shortcuts.
                                    releaseHeldModifiers()
                                    keysOpen = false
                                },
                                modifier = Modifier.size(36.dp),
                            ) {
                                Icon(
                                    Icons.Filled.ContentPaste,
                                    contentDescription = "剪贴板",
                                    tint = if (clipboardOpen) Color(0xFF5EEAD4) else Color.White,
                                )
                            }
                        }
                        if (caps.input) {
                            IconButton(onClick = {
                                keysOpen = !keysOpen
                                if (!keysOpen) releaseHeldModifiers()
                            }, modifier = Modifier.size(36.dp)) {
                                Icon(
                                    Icons.Filled.MoreHoriz,
                                    contentDescription = "组合键",
                                    tint = if (keysOpen) Color(0xFF5EEAD4) else Color.White,
                                )
                            }
                        }
                        // 「只看不控」 is the phone's own switch, so it sits beside
                        // the controls it silences. Only a host that grants input
                        // offers it at all: on an 「仅查看」 host the badge already
                        // says the session is read-only.
                        if (caps.input && !caps.viewOnly) {
                            ViewOnlyToggleButton(
                                viewOnly = viewOnly,
                                onToggle = {
                                    viewOnly = !viewOnly
                                    toolbarVisible = true
                                    android.util.Log.i(
                                        "MolinkSession",
                                        "view-only=$viewOnly",
                                    )
                                },
                            )
                        }
                        IconButton(onClick = {
                            qualityOpen = true
                            toolbarVisible = true
                        }, modifier = Modifier.size(36.dp)) {
                            Icon(
                                Icons.Filled.Tune,
                                // The panel holds both the monitor picker and the
                                // quality tiers, so the label names the picture
                                // rather than one of its two sections.
                                contentDescription = "画面与画质",
                                tint = if (qualityOpen) Color(0xFF5EEAD4) else Color.White,
                            )
                        }
                        if (caps.files && !viewOnlyActive) {
                            IconButton(
                                onClick = { filesOpen = true },
                                modifier = Modifier.size(36.dp),
                            ) {
                                Icon(
                                    Icons.Filled.Folder,
                                    contentDescription = "文件传输",
                                    tint = if (filesOpen) Color(0xFF5EEAD4) else Color.White,
                                )
                            }
                        }
                        // Back to the home page with the session still running; the
                        // home page then shows it as a live session the user can
                        // return to or end. The X is the only way to hang up.
                        IconButton(onClick = { hideSession() }, modifier = Modifier.size(36.dp)) {
                            Icon(
                                Icons.Filled.ArrowBack,
                                contentDescription = "返回首页，保持连接",
                                tint = Color.White,
                            )
                        }
                        IconButton(onClick = onDisconnect, modifier = Modifier.size(36.dp)) {
                            Icon(Icons.Filled.Close, contentDescription = "断开", tint = Color.White)
                        }
                    }
                    if (twoRows) {
                        Text(
                            statusTextWrapped,
                            color = statusColor,
                            fontSize = 11.sp,
                            modifier = Modifier.padding(top = 2.dp),
                            maxLines = 3,
                            overflow = TextOverflow.Ellipsis,
                        )
                    }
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
        // A zoomed picture that looks slightly wrong is easier to trust when
        // the factor is visible; it also makes the state obvious in a
        // screenshot. Double-tap puts it back to 1×.
        if (zoom > 1.001f) {
            Text(
                "%.1f×".format(zoom),
                color = Color(0xFF5EEAD4),
                fontSize = 12.sp,
                modifier = Modifier
                    .align(Alignment.BottomStart)
                    .navigationBarsPadding()
                    .padding(start = 14.dp, bottom = 40.dp)
                    .background(Color(0xE61E2938), RoundedCornerShape(8.dp))
                    .padding(horizontal = 8.dp, vertical = 3.dp),
            )
        }
        if (caps.input && !viewOnlyActive && keysOpen && !filesOpen && !qualityOpen) {
            KeyStrip(
                modifier = Modifier
                    .align(Alignment.BottomCenter)
                    .navigationBarsPadding()
                    .padding(start = 8.dp, end = 8.dp, bottom = 34.dp),
                held = heldModifiers,
                onToggleModifier = { code ->
                    if (heldModifiers.contains(code)) {
                        connection.sendKey(code, false)
                        heldModifiers.remove(code)
                    } else {
                        connection.sendKey(code, true)
                        heldModifiers.add(code)
                    }
                },
                onKey = { code ->
                    // The chord already releases the modifiers it carries;
                    // sending a second key-up would only add noise.
                    connection.sendChord(heldModifiers.toList(), code)
                    heldModifiers.clear()
                },
                onChord = { modifiers, code ->
                    connection.sendChord(modifiers, code)
                    releaseHeldModifiers()
                },
                onClose = {
                    keysOpen = false
                    releaseHeldModifiers()
                },
            )
        }
        if (filesOpen) {
            FilePanel(
                connection = connection,
                canWrite = caps.filesWrite,
                onShowPicture = { filesOpen = false },
                onClose = { filesOpen = false },
            )
        }
        if (qualityOpen) {
            QualityPanel(
                connection = connection,
                quality = quality,
                stats = stats,
                displays = displays,
                // The detail page lives here rather than behind an eighth
                // toolbar icon: that row is already seven wide, and the host
                // name beside it is the part users need to read.
                displayMode = displayMode,
                pointerMode = pointerMode,
                onDisplayMode = onDisplayMode,
                onPointerMode = onPointerMode,
                infoSummary = "${host.address} · $infoStateLabel",
                onOpenInfo = {
                    infoOpen = true
                    toolbarVisible = true
                },
                onSelectDisplay = { index -> connection.selectDisplay(index) },
                audio = audio,
                onMute = { muted -> connection.setSoundMuted(muted) },
                onClose = { qualityOpen = false },
            )
        }
        if (infoOpen) {
            // Drawn after the other panels so closing 画面 behind it is not
            // required: the detail page covers whatever opened it.
            SessionInfoPanel(
                facts = infoFacts,
                connectedAt = connectedAt,
                onClose = { infoOpen = false },
            )
        }
        if (clipboardOpen) {
            ClipboardPanel(
                connection = connection,
                state = clipboard,
                autoCopy = autoCopyClipboard,
                canWrite = caps.clipboardWrite,
                canUpload = caps.filesWrite,
                hostClipboard = sessionScreen?.clipboardSupported == true,
                onAutoCopy = { autoCopyClipboard = it },
                onClose = { clipboardOpen = false },
            )
        }
        if (sessionsOpen && sessions.size > 1) {
            SessionSwitchPanel(
                currentAddress = host.address,
                sessions = sessions,
                onPick = { address ->
                    sessionsOpen = false
                    if (address != host.address) {
                        android.util.Log.i("MolinkSession", "switch to $address")
                        onSwitchSession(address)
                    }
                },
                onClose = { sessionsOpen = false },
            )
        }
    }
}

private fun formatBytes(bytes: Long): String = when {
    bytes >= 1L shl 30 -> "%.1f GB".format(bytes.toDouble() / (1L shl 30))
    bytes >= 1L shl 20 -> "%.1f MB".format(bytes.toDouble() / (1L shl 20))
    bytes >= 1L shl 10 -> "%.0f KB".format(bytes.toDouble() / (1L shl 10))
    else -> "$bytes B"
}

/// The progress line of a running transfer: bytes, speed and time left. The
/// speed is the smoothed rate the queue keeps on the row; it appears once a
/// second reading exists, so a just-started row does not claim "0 B/s".
private fun runningProgress(task: TransferTask): String = buildString {
    append("${task.percent}% · ${formatBytes(task.done)}/${formatBytes(task.size)}")
    val speed = TransferRate.speedLabel(task.rateBps)
    if (speed.isNotEmpty()) {
        append(" · $speed")
        val eta = TransferRate.etaLabel(
            TransferRate.etaSeconds(task.size, task.done, task.rateBps),
        )
        if (eta.isNotEmpty()) append(" · $eta")
    }
}

/// The host folder a row lives in: a volume row carries its own absolute
/// path, every other row is joined onto the displayed folder with the
/// folder's own separator (a Windows host must not see `C:\Users/me`).
private fun entryPath(listingPath: String, entry: RemoteEntry): String {
    if (entry.path.isNotEmpty()) return entry.path
    val separator = if (listingPath.contains('\\')) "\\" else "/"
    val base = listingPath.trimEnd('/', '\\')
    return if (base.isEmpty()) separator + entry.name else "$base$separator${entry.name}"
}

/// Modifiers that latch on tap, and the chords that are one tap each. The
/// strip is a phone stand-in for a physical keyboard: a phone user cannot hold
/// Ctrl and tap C at the same time, so tapping Ctrl latches it at the host and
/// the next key release lets it go. Chords stay explicit so Ctrl+Shift+Esc
/// does not depend on remembering two latches.
private val KEY_MODIFIERS = listOf(
    "ControlLeft" to "Ctrl",
    "AltLeft" to "Alt",
    "ShiftLeft" to "Shift",
    "MetaLeft" to "Win",
)

/// Strip keys, all as browser `KeyboardEvent.code` values the host maps to
/// physical positions.
private val KEY_TAPS = listOf(
    "Escape" to "Esc",
    "Tab" to "Tab",
    "Enter" to "Enter",
    "Backspace" to "⌫",
    "Delete" to "Del",
    "ArrowLeft" to "←",
    "ArrowUp" to "↑",
    "ArrowDown" to "↓",
    "ArrowRight" to "→",
)

private val KEY_CHORDS = listOf(
    Triple(listOf("ControlLeft"), "KeyC", "Ctrl+C"),
    Triple(listOf("ControlLeft"), "KeyV", "Ctrl+V"),
    Triple(listOf("ControlLeft"), "KeyX", "Ctrl+X"),
    Triple(listOf("ControlLeft"), "KeyA", "Ctrl+A"),
    Triple(listOf("ControlLeft"), "KeyZ", "Ctrl+Z"),
    Triple(listOf("ControlLeft"), "KeyS", "Ctrl+S"),
    Triple(listOf("ControlLeft"), "KeyF", "Ctrl+F"),
    Triple(listOf("ControlLeft"), "KeyW", "Ctrl+W"),
    Triple(listOf("ControlLeft", "ShiftLeft"), "Escape", "Ctrl+Shift+Esc"),
    Triple(listOf("AltLeft"), "Tab", "Alt+Tab"),
    Triple(listOf("AltLeft"), "Escape", "Alt+Esc"),
    Triple(listOf("AltLeft"), "F4", "Alt+F4"),
    Triple(listOf("MetaLeft"), "KeyD", "Win+D"),
    Triple(listOf("MetaLeft"), "KeyE", "Win+E"),
)

/// The on-screen key strip: a row of latchable modifiers, a row of single
/// keys and a row of one-tap chords, each scrolling on its own. It sits above
/// the bottom handle (and above the IME when that is open) so a thumb can
/// reach it and the picture keeps its top half visible. On a short screen the
/// rows split into two columns instead of stacking four deep (see the body).
@Composable
private fun KeyStrip(
    modifier: Modifier = Modifier,
    held: List<String>,
    onToggleModifier: (String) -> Unit,
    onKey: (String) -> Unit,
    onChord: (List<String>, String) -> Unit,
    onClose: () -> Unit,
) {
    Column(
        modifier = modifier
            .fillMaxWidth()
            .clip(RoundedCornerShape(12.dp))
            .background(Color(0xF21E2938))
            .border(1.dp, Color(0xFF3A4C62), RoundedCornerShape(12.dp))
            .padding(vertical = 6.dp),
        verticalArrangement = Arrangement.spacedBy(6.dp),
    ) {
        Row(
            modifier = Modifier
                .fillMaxWidth()
                .padding(start = 12.dp, end = 4.dp),
            verticalAlignment = Alignment.CenterVertically,
        ) {
            Text(
                // The chord row holds more than a phone screen shows; say so,
                // otherwise the last visible chip reads as the end of the list.
                if (held.isEmpty()) "组合键 · 快捷键行可左右滑动" else "已按住 " + held.joinToString("+") { code ->
                    KEY_MODIFIERS.firstOrNull { it.first == code }?.second ?: code
                },
                color = if (held.isEmpty()) Color(0xFFA8B5C7) else Color(0xFF5EEAD4),
                fontSize = 11.sp,
                maxLines = 1,
                overflow = TextOverflow.Ellipsis,
                modifier = Modifier.weight(1f),
            )
            IconButton(onClick = onClose, modifier = Modifier.size(26.dp)) {
                Icon(
                    Icons.Filled.Close,
                    contentDescription = "收起组合键",
                    tint = Color(0xFFA8B5C7),
                    modifier = Modifier.size(15.dp),
                )
            }
        }
        // The strip is four rows tall. On a landscape phone (851 × 393 dp) that
        // covers more than half the picture, so a short screen splits the body
        // the same way the 画面 panel does: modifiers and single keys on the
        // left, the chord row on the right. Portrait and tablets keep the
        // single column, where every row already fits.
        val config = LocalConfiguration.current
        if (PanelLayout.twoColumns(config.screenWidthDp, config.screenHeightDp)) {
            Row(
                modifier = Modifier.fillMaxWidth(),
                verticalAlignment = Alignment.Top,
            ) {
                Column(
                    modifier = Modifier.weight(1f),
                    verticalArrangement = Arrangement.spacedBy(6.dp),
                ) {
                    ModifierChips(held, onToggleModifier)
                    TapChips(onKey)
                }
                Column(Modifier.weight(1f)) {
                    ChordChips(onChord)
                }
            }
        } else {
            ModifierChips(held, onToggleModifier)
            TapChips(onKey)
            // Chords get their own row: the arrows alone already fill the width
            // on a phone, and a shortcut buried behind nine arrow keys is a
            // shortcut nobody finds.
            ChordChips(onChord)
        }
    }
}

/// One strip row: the chips scroll sideways when the row is wider than the
/// strip, and each row owns its scroll so a touch on one never moves another.
@Composable
private fun KeyChipRow(content: @Composable RowScope.() -> Unit) {
    Row(
        modifier = Modifier
            .fillMaxWidth()
            .horizontalScroll(rememberScrollState())
            .padding(horizontal = 10.dp),
        verticalAlignment = Alignment.CenterVertically,
        content = content,
    )
}

@Composable
private fun ModifierChips(held: List<String>, onToggle: (String) -> Unit) {
    KeyChipRow {
        for ((code, label) in KEY_MODIFIERS) {
            KeyChip(label, active = held.contains(code)) { onToggle(code) }
        }
    }
}

@Composable
private fun TapChips(onKey: (String) -> Unit) {
    KeyChipRow {
        for ((code, label) in KEY_TAPS) {
            KeyChip(label) { onKey(code) }
        }
    }
}

@Composable
private fun ChordChips(onChord: (List<String>, String) -> Unit) {
    KeyChipRow {
        for ((modifiers, code, label) in KEY_CHORDS) {
            KeyChip(label) { onChord(modifiers, code) }
        }
    }
}

@Composable
private fun KeyChip(label: String, active: Boolean = false, onClick: () -> Unit) {
    Box(
        modifier = Modifier
            .padding(end = 4.dp)
            .clip(RoundedCornerShape(8.dp))
            .background(if (active) Color(0xFF5EEAD4) else Color(0xFF233246))
            .border(
                1.dp,
                if (active) Color(0xFF5EEAD4) else Color(0xFF3A4C62),
                RoundedCornerShape(8.dp),
            )
            .clickable(onClick = onClick)
            .padding(horizontal = 9.dp, vertical = 8.dp),
        contentAlignment = Alignment.Center,
    ) {
        Text(
            label,
            color = if (active) Color(0xFF052E28) else Color(0xFFEEF3FA),
            fontSize = 13.sp,
        )
    }
}

/// The quality picker. A full-screen page for the same reason the file panel
/// is one: a scrim plus sheet swallowed drags in this Compose tree, and a page
/// is also the honest phone shape for a settings list. Choosing a tier sends
/// `session-preset` immediately; the host's acknowledgement is shown verbatim
/// so the user sees the encoder the host actually runs.
@Composable
private fun QualityPanel(
    connection: MolinkConnection,
    quality: QualityState,
    stats: FrameStats,
    displays: DisplayState,
    /// Placement and pointer style, adjustable here as well as on the
    /// settings page. Both are local to the phone: neither reaches the host.
    displayMode: DisplayMode,
    pointerMode: PointerMode,
    onDisplayMode: (DisplayMode) -> Unit,
    onPointerMode: (PointerMode) -> Unit,
    /// One line for the detail row under the acknowledgement.
    infoSummary: String,
    onOpenInfo: () -> Unit,
    onSelectDisplay: (Int) -> Unit,
    /// The host's audio: whether it exists, whether it is playing, and the
    /// user's mute switch. The section is hidden for hosts without sound.
    audio: AudioState,
    onMute: (Boolean) -> Unit,
    onClose: () -> Unit,
) {
    Surface(
        color = Color(0xFF151D2B),
        modifier = Modifier.fillMaxSize(),
    ) {
        Column(
            modifier = Modifier
                .fillMaxSize()
                // The session page hides the system bars; only the cutout is physical.
                .navigationBarsPadding()
                .displayCutoutPadding()
                .padding(horizontal = 14.dp, vertical = 8.dp),
        ) {
            Row(
                modifier = Modifier.fillMaxWidth(),
                verticalAlignment = Alignment.CenterVertically,
            ) {
                Text(
                    "画面",
                    color = Color(0xFFEEF3FA),
                    fontSize = 16.sp,
                    modifier = Modifier.weight(1f),
                )
                IconButton(onClick = onClose) {
                    Icon(Icons.Filled.Close, contentDescription = "关闭", tint = Color(0xFFA8B5C7))
                }
            }
            // A landscape screen has half the height for the same sections, so the
            // panel splits: quality on the left, the summary and the local view
            // preferences on the right, each column scrolling on its own.
            val config = LocalConfiguration.current
            val twoColumns = PanelLayout.twoColumns(config.screenWidthDp, config.screenHeightDp)
            if (twoColumns) {
                Row(modifier = Modifier.weight(1f).padding(top = 10.dp)) {
                    Column(
                        modifier = Modifier.weight(1f).verticalScroll(rememberScrollState()),
                    ) {
                        QualitySection(quality = quality, onSelect = { connection.selectQuality(it) })
                    }
                    Spacer(Modifier.width(18.dp))
                    Column(
                        modifier = Modifier.weight(1f).verticalScroll(rememberScrollState()),
                    ) {
                        PanelSummary(
                            quality = quality,
                            stats = stats,
                            infoSummary = infoSummary,
                            onOpenInfo = onOpenInfo,
                        )
                        Spacer(Modifier.height(12.dp))
                        DisplayTouchSection(displayMode, pointerMode, onDisplayMode, onPointerMode)
                        AudioSection(audio = audio, onMute = onMute)
                        DisplayPickerSection(displays = displays, onSelectDisplay = onSelectDisplay)
                    }
                }
            } else {
                PanelSummary(
                    quality = quality,
                    stats = stats,
                    infoSummary = infoSummary,
                    onOpenInfo = onOpenInfo,
                )
                Box(Modifier.fillMaxWidth().height(1.dp).background(Color(0xFF3A4C62)))
                Column(
                    modifier = Modifier
                        .weight(1f)
                        .padding(top = 10.dp)
                        .verticalScroll(rememberScrollState()),
                ) {
                    DisplayTouchSection(displayMode, pointerMode, onDisplayMode, onPointerMode)
                    Spacer(Modifier.height(10.dp))
                    AudioSection(audio = audio, onMute = onMute)
                    DisplayPickerSection(displays = displays, onSelectDisplay = onSelectDisplay)
                    Spacer(Modifier.height(12.dp))
                    QualitySection(quality = quality, onSelect = { connection.selectQuality(it) })
                }
            }
            Text(
                "画质只作用于这台设备，其他人看到的画面不受影响；双指缩放不会改变主机输出。",
                color = Color(0xFF6B7A90),
                fontSize = 11.sp,
                modifier = Modifier.padding(top = 6.dp),
            )
        }
    }
}

/// Network, the host's acknowledgement and the 连接详情 entry. Pinned above
/// the body on a tall screen; on a short one it scrolls with the right
/// column so the quality tiers start at the top of the panel.
@Composable
private fun PanelSummary(
    quality: QualityState,
    stats: FrameStats,
    infoSummary: String,
    onOpenInfo: () -> Unit,
) {
    Row(
        modifier = Modifier.fillMaxWidth().padding(bottom = 4.dp),
        verticalAlignment = Alignment.CenterVertically,
    ) {
        Text("当前网络", color = Color(0xFFA8B5C7), fontSize = 12.sp)
        Spacer(Modifier.weight(1f))
        Text(
            quality.network.label,
            color = if (quality.network == NetworkKind.NONE) Color(0xFFFF8F87)
            else Color(0xFF5EEAD4),
            fontSize = 13.sp,
        )
    }
    val applied = quality.applied
    // The acknowledgement is taken before the host's encoder switch
    // finishes, so it still names the tile path while a stream already
    // flows. Whenever the client can name what it is decoding -- tile
    // or stream -- that is the honest line; only before the first
    // frame do the ack values stand in.
    Text(
        when {
            applied == null -> "正在等待主机确认画质…"
            stats.codec.isNotEmpty() ->
                "主机已应用：${presetLabel(applied.preset)} · ${applied.fps} fps · " +
                    "当前解码 ${stats.codec}"
            else ->
                "主机已应用：${presetLabel(applied.preset)} · ${applied.fps} fps · " +
                    "${applied.format}/${applied.chroma}"
        },
        color = Color(0xFFA8B5C7),
        fontSize = 11.sp,
        modifier = Modifier.padding(bottom = 4.dp),
    )
    if (quality.error != null) {
        Text(
            quality.error,
            color = Color(0xFFFF8F87),
            fontSize = 11.sp,
            modifier = Modifier.padding(bottom = 4.dp),
        )
    }
    // The detail page: address, versions, decoder path and the copied
    // diagnostics block. It rides here so the toolbar keeps its seven
    // icons and the host name keeps its column.
    Row(
        modifier = Modifier
            .fillMaxWidth()
            .padding(bottom = 8.dp)
            .border(1.dp, Color(0xFF3A4C62), RoundedCornerShape(12.dp))
            .clickable(onClick = onOpenInfo)
            .padding(horizontal = 13.dp, vertical = 9.dp),
        verticalAlignment = Alignment.CenterVertically,
    ) {
        Column(Modifier.weight(1f)) {
            Text("连接详情", color = Color(0xFFEEF3FA), fontSize = 13.sp)
            Text(
                infoSummary,
                color = Color(0xFFA8B5C7),
                fontSize = 11.sp,
                maxLines = 1,
                overflow = TextOverflow.Ellipsis,
            )
        }
        Text("›", color = Color(0xFF5EEAD4), fontSize = 18.sp)
    }
}

/// The two local view preferences as a pair of segmented rows. One definition
/// for both panel layouts so portrait and landscape cannot drift apart.
@Composable
private fun DisplayTouchSection(
    displayMode: DisplayMode,
    pointerMode: PointerMode,
    onDisplayMode: (DisplayMode) -> Unit,
    onPointerMode: (PointerMode) -> Unit,
) {
    // Placement and pointer style first: they change what the
    // picture in front of the user looks like, and both used to
    // cost a trip back to the home page and its settings page.
    Text(
        "显示与触控",
        color = Color(0xFFEEF3FA),
        fontSize = 14.sp,
        modifier = Modifier.padding(top = 2.dp, bottom = 8.dp),
    )
    SegmentRow(
        title = "显示方式",
        options = DisplayMode.entries.map { it.wire to it.label },
        selected = displayMode.wire,
        hint = displayMode.hint,
        onPick = { wire -> onDisplayMode(DisplayMode.fromWire(wire)) },
    )
    SegmentRow(
        title = "触控方式",
        options = PointerMode.entries.map { it.wire to it.label },
        selected = pointerMode.wire,
        hint = pointerMode.hint,
        onPick = { wire -> onPointerMode(PointerMode.fromWire(wire)) },
    )
    Box(Modifier.fillMaxWidth().padding(bottom = 10.dp).height(1.dp).background(Color(0xFF3A4C62)))
}

/// The host's audio switch. Absent for a host with no sound source: a switch
/// there would imply a capability the host does not have.
@Composable
private fun AudioSection(audio: AudioState, onMute: (Boolean) -> Unit) {
    // Sound is a live control, so it sits at the top of the list
    // rather than behind the detail page. Hidden entirely for a
    // host without an audio source: a switch there would imply a
    // capability the host does not have.
    if (audio.available) {
        Row(
            modifier = Modifier
                .fillMaxWidth()
                .padding(bottom = 6.dp)
                .border(1.dp, Color(0xFF3A4C62), RoundedCornerShape(12.dp))
                .background(Color(0x1F1E2938), RoundedCornerShape(12.dp))
                .padding(horizontal = 13.dp, vertical = 10.dp),
            verticalAlignment = Alignment.CenterVertically,
        ) {
            Column(Modifier.weight(1f)) {
                Text("声音", color = Color(0xFFEEF3FA), fontSize = 14.sp)
                Text(
                    when {
                        audio.muted -> "已静音：不再向主机请求声音。"
                        // Focus paused the track: a transient loss
                        // (call, beep) keeps the stream, a
                        // permanent one stopped it until the user
                        // asks again.
                        audio.pausedByFocus ->
                            AudioFocusPolicy.pauseLabel(permanent = !audio.playing)
                        audio.playing -> "正在播放主机的声音" +
                            (audio.format?.let { " · ${it.label()}" } ?: "")
                        else -> "会话页打开时自动播放主机的声音。"
                    },
                    color = if (audio.pausedByFocus && !audio.muted) Color(0xFFFFC66D)
                    else Color(0xFFA8B5C7),
                    fontSize = 11.sp,
                )
                if (audio.notice.isNotEmpty()) {
                    Text(
                        audio.notice,
                        color = Color(0xFFFF8F87),
                        fontSize = 11.sp,
                    )
                }
            }
            Switch(checked = !audio.muted, onCheckedChange = { on -> onMute(!on) })
        }
    }
}

/// Monitor picker; empty for a single-screen host, which is why the caller can
/// hand it in unconditionally.
@Composable
private fun DisplayPickerSection(displays: DisplayState, onSelectDisplay: (Int) -> Unit) {
    // A host with one screen has nothing to choose; the section
    // only exists when the welcome listed several monitors.
    if (displays.switchable) {
        Text("显示器", color = Color(0xFFEEF3FA), fontSize = 14.sp)
        Text(
            "主机正在采集的屏幕；切换对这台主机上的所有会话生效。",
            color = Color(0xFFA8B5C7),
            fontSize = 11.sp,
            modifier = Modifier.padding(top = 2.dp, bottom = 8.dp),
        )
        displays.displays.forEach { display ->
            val selected = display.index == displays.current
            val pending = display.index == displays.pending
            Row(
                modifier = Modifier
                    .fillMaxWidth()
                    .padding(bottom = 6.dp)
                    .border(
                        width = 1.dp,
                        color = if (selected) Color(0xFF5EEAD4) else Color(0xFF3A4C62),
                        shape = RoundedCornerShape(12.dp),
                    )
                    .background(
                        color = if (selected) Color(0x1F5EEAD4) else Color(0x001E2938),
                        shape = RoundedCornerShape(12.dp),
                    )
                    .clickable { onSelectDisplay(display.index) }
                    .padding(horizontal = 13.dp, vertical = 10.dp),
                verticalAlignment = Alignment.CenterVertically,
            ) {
                Column(Modifier.weight(1f)) {
                    Text(
                        display.label(),
                        color = if (selected) Color(0xFF5EEAD4) else Color(0xFFEEF3FA),
                        fontSize = 14.sp,
                    )
                    val note = when {
                        pending -> "正在切换…"
                        else -> display.badge()
                    }
                    if (note.isNotEmpty()) {
                        Text(
                            note,
                            color = if (pending) Color(0xFFFFC66D) else Color(0xFFA8B5C7),
                            fontSize = 11.sp,
                        )
                    }
                }
                if (selected) {
                    Icon(
                        Icons.Filled.Check,
                        contentDescription = "正在使用",
                        tint = Color(0xFF5EEAD4),
                    )
                }
            }
        }
    }
}

/// The quality tiers. The heading is written here rather than by the caller:
/// a single-screen host used to reach the list with no title above it.
@Composable
private fun QualitySection(quality: QualityState, onSelect: (QualityTier) -> Unit) {
    Text(
        "画质",
        color = Color(0xFFEEF3FA),
        fontSize = 14.sp,
        modifier = Modifier.padding(top = 2.dp, bottom = 8.dp),
    )
    QualityTier.entries.forEach { tier ->
        val selected = tier == quality.tier
        val plan = planFor(tier, quality.network)
        Row(
            modifier = Modifier
                .fillMaxWidth()
                .padding(bottom = 8.dp)
                .border(
                    width = 1.dp,
                    color = if (selected) Color(0xFF5EEAD4) else Color(0xFF3A4C62),
                    shape = RoundedCornerShape(12.dp),
                )
                .background(
                    color = if (selected) Color(0x1F5EEAD4) else Color(0x001E2938),
                    shape = RoundedCornerShape(12.dp),
                )
                .clickable { onSelect(tier) }
                .padding(horizontal = 13.dp, vertical = 11.dp),
            verticalAlignment = Alignment.CenterVertically,
        ) {
            Column(Modifier.weight(1f)) {
                Text(
                    tier.label,
                    color = if (selected) Color(0xFF5EEAD4) else Color(0xFFEEF3FA),
                    fontSize = 14.sp,
                )
                Text(
                    tier.hint,
                    color = Color(0xFFA8B5C7),
                    fontSize = 11.sp,
                )
                if (tier == QualityTier.AUTO) {
                    Text(
                        "${quality.network.label}下：${planSummary(plan)}",
                        color = Color(0xFF5EEAD4),
                        fontSize = 11.sp,
                    )
                }
            }
            if (selected) {
                Icon(
                    Icons.Filled.Check,
                    contentDescription = "已选择",
                    tint = Color(0xFF5EEAD4),
                )
            }
        }
    }
}

/// One labelled two-choice row (适应/铺满, 直接指针/触控板). A row rather than
/// a switch because both choices have a name worth reading, and the hint under
/// it explains the one currently chosen instead of the pair.
@Composable
private fun SegmentRow(
    title: String,
    options: List<Pair<String, String>>,
    selected: String,
    hint: String,
    onPick: (String) -> Unit,
) {
    Column(Modifier.fillMaxWidth().padding(bottom = 10.dp)) {
        Text(title, color = Color(0xFFA8B5C7), fontSize = 12.sp)
        Row(
            modifier = Modifier.fillMaxWidth().padding(top = 5.dp),
            horizontalArrangement = Arrangement.spacedBy(8.dp),
        ) {
            options.forEach { (wire, label) ->
                val on = wire == selected
                Box(
                    modifier = Modifier
                        .weight(1f)
                        .border(
                            width = 1.dp,
                            color = if (on) Color(0xFF5EEAD4) else Color(0xFF3A4C62),
                            shape = RoundedCornerShape(12.dp),
                        )
                        .background(
                            color = if (on) Color(0x1F5EEAD4) else Color(0x001E2938),
                            shape = RoundedCornerShape(12.dp),
                        )
                        .clickable { onPick(wire) }
                        .padding(vertical = 9.dp),
                    contentAlignment = Alignment.Center,
                ) {
                    Text(
                        label,
                        color = if (on) Color(0xFF5EEAD4) else Color(0xFFEEF3FA),
                        fontSize = 13.sp,
                    )
                }
            }
        }
        Text(
            hint,
            color = Color(0xFF6B7A90),
            fontSize = 11.sp,
            modifier = Modifier.padding(top = 4.dp),
        )
    }
}

/// The in-session switcher: every live session with its current state, the one
/// on screen marked. A tap on another row swaps the picture -- each session
/// already owns its socket, decoder and cached frame, so this is a page change
/// and never a reconnect. A failed row is listed too and carries its own 重试:
/// the current picture is not disturbed by restarting another session, and the
/// row that needs a verification code still points at its page.
@Composable
private fun SessionSwitchPanel(
    currentAddress: String,
    sessions: List<SessionRuntime>,
    onPick: (String) -> Unit,
    onClose: () -> Unit,
) {
    Surface(
        color = Color(0xFF151D2B),
        modifier = Modifier.fillMaxSize(),
    ) {
        Column(
            modifier = Modifier
                .fillMaxSize()
                // The session page hides the system bars; only the cutout is physical.
                .navigationBarsPadding()
                .displayCutoutPadding()
                .padding(horizontal = 14.dp, vertical = 8.dp),
        ) {
            Row(
                modifier = Modifier.fillMaxWidth(),
                verticalAlignment = Alignment.CenterVertically,
            ) {
                Text(
                    "切换会话 · ${sessions.size} 路",
                    color = Color(0xFFEEF3FA),
                    fontSize = 16.sp,
                    modifier = Modifier.weight(1f),
                )
                IconButton(onClick = onClose) {
                    Icon(Icons.Filled.Close, contentDescription = "关闭", tint = Color(0xFFA8B5C7))
                }
            }
            // The note follows the rows instead of asserting that every
            // session is up: a failed row right below used to contradict it.
            var online by remember(sessions) {
                mutableStateOf(
                    sessions.count { it.connection.state.value is ConnectionState.Connected },
                )
            }
            LaunchedEffect(sessions) {
                sessions.forEach { runtime ->
                    launch {
                        runtime.connection.state.collect {
                            online = sessions.count { it.connection.state.value is ConnectionState.Connected }
                        }
                    }
                }
            }
            Text(
                switchNote(sessions.size, online),
                color = Color(0xFFA8B5C7),
                fontSize = 11.sp,
                modifier = Modifier.padding(bottom = 10.dp),
            )
            Column(
                modifier = Modifier
                    .weight(1f)
                    .verticalScroll(rememberScrollState()),
            ) {
                // The session being watched comes first so 返回 is always the
                // top row; the rest follow by display name, the same order the
                // home page uses for its cards.
                sessions
                    .sortedWith(
                        compareBy(
                            { it.host.address != currentAddress },
                            { it.label.lowercase() },
                        ),
                    )
                    .forEach { runtime ->
                        SwitchRow(
                            runtime = runtime,
                            current = runtime.host.address == currentAddress,
                            onPick = { onPick(runtime.host.address) },
                        )
                    }
            }
        }
    }
}

/// One row of the switcher. The state line is the notification's line, so the
/// shade and this list never disagree about a session.
@Composable
private fun SwitchRow(runtime: SessionRuntime, current: Boolean, onPick: () -> Unit) {
    val state by runtime.connection.state.collectAsState()
    val status = com.molink.app.notify.noticeStatus(state)
    val tint = when (state) {
        is ConnectionState.Connected -> Color(0xFF5EEAD4)
        is ConnectionState.Reconnecting -> Color(0xFFFFC66D)
        is ConnectionState.Failed -> Color(0xFFFF8F87)
        else -> Color(0xFFA8B5C7)
    }
    val title = runtime.label.ifBlank { runtime.host.address }
    Row(
        modifier = Modifier
            .fillMaxWidth()
            .padding(bottom = 6.dp)
            .border(
                width = 1.dp,
                color = if (current) Color(0xFF5EEAD4) else Color(0xFF3A4C62),
                shape = RoundedCornerShape(12.dp),
            )
            .background(
                color = if (current) Color(0x1F5EEAD4) else Color(0x001E2938),
                shape = RoundedCornerShape(12.dp),
            )
            .clickable(enabled = !current, onClick = onPick)
            .padding(horizontal = 13.dp, vertical = 10.dp),
        verticalAlignment = Alignment.CenterVertically,
    ) {
        Column(Modifier.weight(1f)) {
            Row(verticalAlignment = Alignment.CenterVertically) {
                Text(
                    title,
                    color = if (current) Color(0xFF5EEAD4) else Color(0xFFEEF3FA),
                    fontSize = 14.sp,
                    maxLines = 1,
                    overflow = TextOverflow.Ellipsis,
                    modifier = Modifier.weight(1f, fill = false),
                )
                if (current) {
                    Spacer(Modifier.width(6.dp))
                    Text(
                        "当前",
                        color = Color(0xFF052E28),
                        fontSize = 10.sp,
                        modifier = Modifier
                            .background(Color(0xFF5EEAD4), RoundedCornerShape(6.dp))
                            .padding(horizontal = 6.dp, vertical = 1.dp),
                    )
                }
            }
            Text(
                status.text,
                color = tint,
                fontSize = 12.sp,
                maxLines = 1,
                overflow = TextOverflow.Ellipsis,
                modifier = Modifier.padding(top = 2.dp),
            )
            // A renamed session keeps its address here; an address-titled row
            // would only repeat itself.
            switchRowAddress(runtime.label, runtime.host.address)?.let { address ->
                Text(
                    address,
                    color = Color(0xFFA8B5C7),
                    fontSize = 11.sp,
                    maxLines = 1,
                    overflow = TextOverflow.Ellipsis,
                )
            }
        }
        if (!current) {
            // A failed or backing-off row can be restarted from here: the
            // user is watching another picture and should not have to switch
            // pages just to hit 重新连接 on the failed one. It retries where it
            // stands, so the current picture keeps its socket and its frame.
            if (com.molink.app.notify.canRetry(state)) {
                Spacer(Modifier.width(8.dp))
                Text(
                    "重试",
                    color = Color(0xFFFFC66D),
                    fontSize = 12.sp,
                    modifier = Modifier
                        .border(1.dp, Color(0x66FFC66D), RoundedCornerShape(8.dp))
                        .clickable {
                            android.util.Log.i(
                                "MolinkSession",
                                "switch row retry: ${runtime.host.address}",
                            )
                            runtime.connection.retryNow()
                        }
                        .padding(horizontal = 9.dp, vertical = 4.dp),
                )
                // The retry chip and the switch arrow are two different
                // actions; without a gap the arrow reads as its icon.
                Spacer(Modifier.width(6.dp))
            }
            Icon(
                Icons.Filled.PlayArrow,
                contentDescription = "切换到该会话",
                tint = Color(0xFF5EEAD4),
            )
        }
    }
}

/// Text clipboard, both ways.
///
/// The top half mirrors the host's clipboard: the host announces it on connect
/// and after every change, and with auto-copy on it is already on the phone's
/// clipboard (the pill over the picture says so). "复制到手机" is the manual
/// fallback after the user turned auto-copy off.
///
/// The bottom half is the send path. Android only lets the foreground app read
/// its own clipboard, so the phone's copy is pulled in with one tap ("从手机
/// 粘贴") into a draft the user can edit before it goes to the host.
@Composable
private fun ClipboardPanel(
    connection: MolinkConnection,
    state: ClipboardState,
    autoCopy: Boolean,
    /// `welcome.capabilities.clipboard_write`: the host may grant reading its
    /// clipboard without letting this phone replace it.
    canWrite: Boolean,
    /// `welcome.capabilities.files_write`: sending phone files needs both an
    /// upload (a real host path) and the clipboard write above.
    canUpload: Boolean,
    /// `welcome.clipboard`: a core built without a clipboard backend accepts
    /// uploads but cannot put anything on the host clipboard. The file picker
    /// stays off there, so the user does not wait for an upload that can only
    /// end in "cannot paste".
    hostClipboard: Boolean,
    onAutoCopy: (Boolean) -> Unit,
    onClose: () -> Unit,
) {
    val context = LocalContext.current
    val manager = remember(context) { context.getSystemService(ClipboardManager::class.java) }
    // The file list rows follow the transfer each 下载 started; the tasks live
    // in the session's transfer queue, next to the file panel's own rows.
    val tasks by connection.files.tasks.collectAsState()
    val send by connection.files.clipboardSend.collectAsState()
    var draft by remember { mutableStateOf("") }
    // Panel-local feedback (the phone side of the clipboard); host failures
    // arrive through `state.notice`.
    var localNote by remember { mutableStateOf("") }
    val filePicker = rememberLauncherForActivityResult(
        ActivityResultContracts.OpenMultipleDocuments(),
    ) { uris ->
        if (uris.isNotEmpty()) {
            connection.files.sendFilesToClipboard(uris)
            localNote = ""
        }
    }

    // Opening the panel is also a refresh: the host's clipboard may have
    // changed since the last announcement this session received.
    LaunchedEffect(Unit) { connection.requestClipboard() }

    fun phoneClipboardText(): String {
        val clip = manager?.primaryClip ?: return ""
        if (clip.itemCount == 0) return ""
        return clip.getItemAt(0).coerceToText(context)?.toString().orEmpty()
    }

    Surface(color = Color(0xFF151D2B), modifier = Modifier.fillMaxSize()) {
        Column(
            modifier = Modifier
                .fillMaxSize()
                // The session page hides the system bars; only the cutout is physical.
                .navigationBarsPadding()
                .displayCutoutPadding()
                .imePadding()
                .padding(horizontal = 14.dp, vertical = 8.dp),
        ) {
            Row(
                modifier = Modifier.fillMaxWidth(),
                verticalAlignment = Alignment.CenterVertically,
            ) {
                Text(
                    "剪贴板",
                    color = Color(0xFFEEF3FA),
                    fontSize = 16.sp,
                    modifier = Modifier.weight(1f),
                )
                IconButton(onClick = onClose) {
                    Icon(Icons.Filled.Close, contentDescription = "关闭", tint = Color(0xFFA8B5C7))
                }
            }
            // The composer comes before the scrolling half on purpose. Both
            // halves are read in one place and written in the other: the host's
            // clipboard, the file picker and the auto-receive switch live in
            // the scroll area below, while this bar is where the text goes. A
            // landscape keyboard leaves about 140 dp above it, and in a single
            // scrolling column the field and its 发送 button ended up under the
            // keyboard, so the text just typed could not be sent without
            // closing the keyboard first. Measured before the weighted half, the
            // bar always keeps its height; the keyboard only shortens the scroll
            // area.
            Column(Modifier.fillMaxWidth().padding(top = 2.dp)) {
                Box(Modifier.fillMaxWidth().height(1.dp).background(Color(0xFF3A4C62)))
                // The field and its two actions come first: they are measured
                // before the status lines, so a short page clips the notice
                // rather than the buttons (at 1.3x font a squeezed column had
                // room for the notice and none for the 发送 label).
                Row(
                    modifier = Modifier.fillMaxWidth().padding(top = 6.dp),
                    verticalAlignment = Alignment.Bottom,
                ) {
                    Box(
                        modifier = Modifier
                            .weight(1f)
                            .heightIn(min = 48.dp, max = 96.dp)
                            .border(1.dp, Color(0xFF3A4C62), RoundedCornerShape(12.dp))
                            .background(Color(0xFF1E2938), RoundedCornerShape(12.dp))
                            .padding(horizontal = 10.dp, vertical = 8.dp),
                    ) {
                        if (draft.isEmpty()) {
                            Text(
                                "在这里输入要发送的文本，或点「从手机粘贴」。",
                                color = Color(0xFF6B7A90),
                                fontSize = 11.sp,
                            )
                        }
                        BasicTextField(
                            value = draft,
                            onValueChange = { draft = it },
                            textStyle = TextStyle(color = Color(0xFFEEF3FA), fontSize = 12.sp),
                            modifier = Modifier.fillMaxWidth(),
                        )
                    }
                    Spacer(Modifier.width(6.dp))
                    TextButton(onClick = {
                        val text = phoneClipboardText()
                        if (text.isEmpty()) {
                            localNote = "手机剪贴板没有文本。"
                        } else {
                            draft = text
                            localNote = "已从手机剪贴板取到 ${ClipboardText.summary(text)}。"
                        }
                    }) {
                        Text("从手机粘贴", fontSize = 12.sp)
                    }
                    Spacer(Modifier.width(2.dp))
                    Button(
                        onClick = { connection.sendClipboard(draft) },
                        shape = RoundedCornerShape(50),
                        enabled = canWrite && draft.isNotEmpty(),
                    ) {
                        Text("发送", fontSize = 13.sp)
                    }
                }
                if (state.notice.isNotEmpty() || localNote.isNotEmpty()) {
                    // Notices can be two lines each; the cap keeps them from
                    // eating the composer on a short landscape page.
                    Column(
                        modifier = Modifier
                            .fillMaxWidth()
                            .heightIn(max = 64.dp)
                            .verticalScroll(rememberScrollState()),
                    ) {
                        if (state.notice.isNotEmpty()) {
                            Text(
                                state.notice,
                                color = if (state.noticeError) Color(0xFFFF8F87) else Color(0xFFA8B5C7),
                                fontSize = 11.sp,
                            )
                        }
                        if (localNote.isNotEmpty()) {
                            Text(
                                localNote,
                                color = Color(0xFFA8B5C7),
                                fontSize = 11.sp,
                            )
                        }
                    }
                }
                if (!canWrite) {
                    Text(
                        "主机未授予写入剪贴板的权限，本会话只能读取。",
                        color = Color(0xFFA8B5C7),
                        fontSize = 11.sp,
                        modifier = Modifier.padding(top = 4.dp),
                    )
                }
            }
            BoxWithConstraints(Modifier.fillMaxWidth().weight(1f)) {
            // A keyboard in landscape leaves this half about 16 dp: too little
            // for the host text, the file picker and the switch, and enough
            // only to clip a section label in half. Like the file panel's
            // navigation rows it steps aside while the keyboard is up and
            // comes back when the keyboard closes.
            if (maxHeight >= 96.dp) {
            Column(
                modifier = Modifier
                    .fillMaxSize()
                    .verticalScroll(rememberScrollState())
                    // The composer floats over this column; the padding keeps
                    // the last lines of the host's text reachable above it.
                    .padding(bottom = 104.dp),
            ) {
            Text(
                "主机剪贴板",
                color = Color(0xFF5EEAD4),
                fontSize = 12.sp,
                modifier = Modifier.padding(top = 6.dp),
            )
            if (state.files.isEmpty()) {
                Text(
                    if (state.remoteText.isEmpty()) "还没有收到主机的剪贴板内容。"
                    else ClipboardText.summary(state.remoteText),
                    color = Color(0xFF6B7A90),
                    fontSize = 11.sp,
                    modifier = Modifier.padding(bottom = 6.dp),
                )
                Box(
                    modifier = Modifier
                        .fillMaxWidth()
                        .border(1.dp, Color(0xFF3A4C62), RoundedCornerShape(12.dp))
                        .background(Color(0xFF1E2938), RoundedCornerShape(12.dp))
                        .padding(horizontal = 12.dp, vertical = 10.dp),
                ) {
                    SelectionContainer {
                        Text(
                            state.remoteText.ifEmpty { "（空）" },
                            color = if (state.remoteText.isEmpty()) Color(0xFF6B7A90) else Color(0xFFEEF3FA),
                            fontSize = 12.sp,
                            maxLines = 8,
                            overflow = TextOverflow.Ellipsis,
                        )
                    }
                }
                Row(
                    modifier = Modifier.fillMaxWidth().padding(top = 8.dp),
                    verticalAlignment = Alignment.CenterVertically,
                ) {
                    Button(
                        onClick = {
                            if (state.remoteText.isEmpty()) {
                                localNote = "主机剪贴板是空的，没有可复制的文本。"
                            } else {
                                manager?.setPrimaryClip(
                                    ClipData.newPlainText("moLink", state.remoteText),
                                )
                                localNote = "已复制到手机剪贴板（${ClipboardText.summary(state.remoteText)}）。"
                            }
                        },
                        shape = RoundedCornerShape(50),
                        modifier = Modifier.weight(1f),
                    ) {
                        Text("复制到手机", fontSize = 13.sp)
                    }
                    Spacer(Modifier.width(8.dp))
                    TextButton(onClick = { connection.requestClipboard() }) {
                        Text("刷新", fontSize = 13.sp)
                    }
                }
            } else {
                // The host clipboard holds files, not text: showing an empty
                // text box beside them would claim the opposite. Each file can
                // be taken into Download/moLink, and the row follows the task
                // the tap started (progress, cancel, open).
                Text(
                    "主机复制了 ${state.files.size} 个文件。",
                    color = Color(0xFF6B7A90),
                    fontSize = 11.sp,
                    modifier = Modifier.padding(bottom = 6.dp),
                )
                state.files.forEach { file ->
                    ClipboardFileRow(
                        file = file,
                        task = clipboardTaskFor(file, tasks),
                        onDownload = {
                            connection.files.downloadClipboardFile(file)
                            localNote = ""
                        },
                        onRetry = { taskId ->
                            connection.files.retry(taskId)
                            localNote = ""
                        },
                        onCancel = { taskId -> connection.files.cancel(taskId) },
                        onOpen = { taskId -> connection.files.open(taskId) },
                    )
                }
                Row(
                    modifier = Modifier.fillMaxWidth().padding(top = 4.dp),
                    verticalAlignment = Alignment.CenterVertically,
                ) {
                    Text(
                        "下载后保存在 Download/moLink。",
                        color = Color(0xFF6B7A90),
                        fontSize = 10.sp,
                        modifier = Modifier.weight(1f),
                    )
                    TextButton(onClick = { connection.requestClipboard() }) {
                        Text("刷新", fontSize = 13.sp)
                    }
                }
            }
            Box(Modifier.fillMaxWidth().padding(top = 10.dp).height(1.dp).background(Color(0xFF3A4C62)))
            Text(
                "发送文件到主机",
                color = Color(0xFF5EEAD4),
                fontSize = 12.sp,
                modifier = Modifier.padding(top = 12.dp, bottom = 6.dp),
            )
            Text(
                "选中的文件先上传到主机，再放进主机的文件剪贴板；在远程桌面里按 Ctrl+V 就能粘贴。",
                color = Color(0xFF6B7A90),
                fontSize = 11.sp,
            )
            Row(
                modifier = Modifier.fillMaxWidth().padding(top = 8.dp),
                verticalAlignment = Alignment.CenterVertically,
            ) {
                Button(
                    onClick = { filePicker.launch(arrayOf("*/*")) },
                    shape = RoundedCornerShape(50),
                    enabled = canWrite && canUpload && hostClipboard && !send.running,
                ) {
                    Text("选择文件 · 可多选", fontSize = 13.sp)
                }
                if (!canWrite || !canUpload || !hostClipboard) {
                    Spacer(Modifier.width(8.dp))
                    Text(
                        when {
                            !canUpload -> "主机未授予上传文件的权限。"
                            !canWrite -> "主机未授予写入剪贴板的权限。"
                            else -> "主机没有启用剪贴板，文件放不进去。"
                        },
                        color = Color(0xFFA8B5C7),
                        fontSize = 11.sp,
                    )
                }
            }
            if (send.running || send.message.isNotEmpty()) {
                val uploading =
                    if (send.running && send.settled < send.total) {
                        "正在上传 ${send.settled}/${send.total}…"
                    } else {
                        ""
                    }
                Text(
                    listOf(uploading, send.message).filter { it.isNotEmpty() }.joinToString(" "),
                    color = if (send.failed) Color(0xFFFF8F87) else Color(0xFFA8B5C7),
                    fontSize = 11.sp,
                    modifier = Modifier.padding(top = 6.dp),
                )
            }
            Row(
                modifier = Modifier.fillMaxWidth().padding(top = 14.dp),
                verticalAlignment = Alignment.CenterVertically,
            ) {
                Column(Modifier.weight(1f)) {
                    Text("自动接收主机剪贴板", color = Color(0xFFEEF3FA), fontSize = 13.sp)
                    Text(
                        "主机复制内容时自动写入手机剪贴板。",
                        color = Color(0xFF6B7A90),
                        fontSize = 11.sp,
                    )
                }
                Switch(checked = autoCopy, onCheckedChange = onAutoCopy)
            }
            Text(
                "发送会覆盖主机当前的剪贴板，主机上正在使用的程序随后粘贴到的就是这段文本。",
                color = Color(0xFF6B7A90),
                fontSize = 11.sp,
                modifier = Modifier.padding(top = 10.dp, bottom = 8.dp),
            )
            }
            }
            }
        }
    }
}

/// One file the host put on its clipboard, with the state of the transfer its
/// 下载 button started. A row without a task is the resting state; a running
/// task shows its own percentage here so the tap has a visible effect without
/// sending the user to the file panel.
@Composable
private fun ClipboardFileRow(
    file: HostClipboardFile,
    task: TransferTask?,
    onDownload: () -> Unit,
    onRetry: (Long) -> Unit,
    onCancel: (Long) -> Unit,
    onOpen: (Long) -> Unit,
) {
    Box(
        modifier = Modifier
            .fillMaxWidth()
            .padding(bottom = 6.dp)
            .border(1.dp, Color(0xFF3A4C62), RoundedCornerShape(12.dp))
            .background(Color(0xFF1E2938), RoundedCornerShape(12.dp))
            .padding(start = 12.dp, end = 6.dp, top = 8.dp, bottom = 8.dp),
    ) {
        Row(verticalAlignment = Alignment.CenterVertically) {
            Column(Modifier.weight(1f)) {
                Text(
                    file.name,
                    color = Color(0xFFEEF3FA),
                    fontSize = 12.sp,
                    maxLines = 1,
                    overflow = TextOverflow.Ellipsis,
                )
                Text(
                    when {
                        task == null -> formatBytes(file.size) + " · 点「下载」取回"
                        task.status == TransferStatus.DONE -> "已保存到 Download/moLink"
                        task.status == TransferStatus.FAILED -> task.detail.ifEmpty { "下载失败" }
                        task.active && task.size > 0 -> runningProgress(task)
                        else -> task.detail.ifEmpty { "已取消" }
                    },
                    color = if (task?.status == TransferStatus.FAILED) {
                        Color(0xFFFF8F87)
                    } else {
                        Color(0xFF6B7A90)
                    },
                    fontSize = 10.sp,
                    maxLines = 2,
                    overflow = TextOverflow.Ellipsis,
                )
            }
            if (task == null) {
                TextButton(onClick = onDownload) { Text("下载", fontSize = 12.sp) }
            } else if (task.active) {
                TextButton(onClick = { onCancel(task.id) }) { Text("取消", fontSize = 12.sp) }
            } else if (task.status == TransferStatus.DONE) {
                TextButton(onClick = { onOpen(task.id) }) { Text("打开", fontSize = 12.sp) }
            } else if (task.status == TransferStatus.FAILED) {
                TextButton(onClick = { onRetry(task.id) }) { Text("重试", fontSize = 12.sp) }
            } else {
                TextButton(onClick = onDownload) { Text("下载", fontSize = 12.sp) }
            }
        }
    }
}

private fun planSummary(plan: PresetPlan): String {
    val rate = if (plan.bitrateKbps > 0) {
        String.format(java.util.Locale.US, "%.1f Mbps 上限", plan.bitrateKbps / 1000.0)
    } else {
        "自动码率"
    }
    return "${plan.fps} fps · $rate"
}

/// Chinese name for the preset the host echoed. `custom` is the plan the app
/// derives for cellular, whose row in the picker is 自动.
private fun presetLabel(wire: String): String = when (wire) {
    "custom" -> "自定义"
    else -> QualityTier.fromWire(wire)?.label ?: wire.ifBlank { "未知" }
}

/// File transfer: browse the host, download a file into `Download/moLink`,
/// upload a picked file, and watch one queue with live progress. The panel is
/// deliberately modal -- a mis-tap on the picture while a row is sliding must
/// not click the remote desktop.
@OptIn(androidx.compose.foundation.ExperimentalFoundationApi::class)
@Composable
private fun FilePanel(
    connection: MolinkConnection,
    /// `welcome.capabilities.files_write`: a host may grant browsing and
    /// downloads while refusing uploads and new folders for this session.
    canWrite: Boolean,
    /// The 画面 tab beside 文件 on the panel's first row: it leaves the file
    /// page for the picture instead of just closing the overlay, so the
    /// session reads as two tabs rather than a modal that appears from nowhere.
    onShowPicture: () -> Unit,
    onClose: () -> Unit,
) {
    val listing by connection.files.listing.collectAsState()
    val tasks by connection.files.tasks.collectAsState()
    val notice by connection.files.notice.collectAsState()
    // The folder on screen when 上传 was tapped. The picker is a separate
    // activity; the panel is still on that same folder when it returns, so the
    // choice is recorded here and the files land there.
    var uploadDest by remember { mutableStateOf("") }
    val picker = rememberLauncherForActivityResult(
        ActivityResultContracts.OpenMultipleDocuments(),
    ) { uris -> if (uris.isNotEmpty()) connection.files.upload(uris, uploadDest) }

    val context = LocalContext.current
    val settings = remember { AppSettings(context) }
    // The order survives leaving the panel; the query is per folder, because
    // a filter typed for one folder reads as a broken list in the next one.
    var sort by remember { mutableStateOf(settings.browseSort()) }
    var query by remember { mutableStateOf("") }
    // Several files can be taken in one action: a long press on a file (or the
    // 多选 icon in the path row) starts the selection. The selection belongs to
    // the folder on screen, so any folder change drops it.
    var selecting by remember { mutableStateOf(false) }
    var selected by remember { mutableStateOf(emptySet<String>()) }
    // 新建文件夹: the dialog keeps the typed name until the host answers, and
    // the path it will be created in is the folder on screen.
    var newFolderOpen by remember { mutableStateOf(false) }
    var folderDraft by remember { mutableStateOf("") }
    // 全部取消: a batch download queues a dozen rows at once, and stopping
    // them one by one is not a queue action. The dialog re-reads the live
    // task list, so the count it warns about is the one being stopped.
    var cancelAllOpen by remember { mutableStateOf(false) }
    val focus = LocalFocusManager.current
    val keyboard = LocalSoftwareKeyboardController.current
    // A query typed for one folder reads as a broken list in the next one,
    // and a user who just tapped into a folder does not want the keyboard
    // still covering the bottom half of the folder they opened.
    LaunchedEffect(listing?.path) {
        query = ""
        selecting = false
        selected = emptySet()
        focus.clearFocus()
        keyboard?.hide()
    }

    LaunchedEffect(Unit) {
        // The 文件 tab starts at the host's roots. A remembered folder was the
        // old panel's convenience; the tab is expected to show what the host
        // offers, and 磁盘与文件夹 stays one tap away once inside a folder.
        if (connection.files.listing.value == null) connection.files.browseRoots()
    }

    // Full-screen rather than a bottom sheet with a scrim: a scrim's tap
    // handler sat under the panel and swallowed list drags on the emulator,
    // and a modal page is also the honest shape for a phone file manager.
    Surface(
        color = Color(0xFF151D2B),
        modifier = Modifier.fillMaxSize(),
    ) {
        // The panel is drawn inside the session page's IME padding, so a
        // keyboard takes its height rather than covering it. `maxHeight` here
        // is therefore what is left above the keyboard, and a landscape screen
        // leaves too little for the title and path rows plus a usable search
        // field (see `FileChrome`).
        BoxWithConstraints(
            modifier = Modifier
                .fillMaxSize()
                // The session page hides the system bars; only the cutout is physical.
                .navigationBarsPadding()
                .displayCutoutPadding()
                .padding(horizontal = 14.dp, vertical = 8.dp),
        ) {
            val compact = FileChrome.compact(maxHeight.value)
            val entries = listing?.entries.orEmpty()
            val rows = BrowseList.arrange(entries, query, sort)
            Column(
                modifier = Modifier.fillMaxSize(),
            ) {
                // The title and path rows are navigation chrome; in the space a
                // landscape keyboard leaves there is no room for them beside
                // the matches. The search field below keeps its place in both
                // shapes: swapping it for a copy would lose its focus, and the
                // keyboard closed the instant it opened.
                if (!compact) {
                    Row(
                        modifier = Modifier.fillMaxWidth(),
                        verticalAlignment = Alignment.CenterVertically,
                    ) {
                        // Two tabs of one session: the picture and this file
                        // page. 画面 returns to the remote screen with the
                        // socket untouched; 文件 is where this panel already
                        // is, so it is drawn selected and not clickable.
                        Text(
                            "画面",
                            color = Color(0xFFA8B5C7),
                            fontSize = 14.sp,
                            modifier = Modifier
                                .clip(RoundedCornerShape(50))
                                .clickable { onShowPicture() }
                                .padding(horizontal = 12.dp, vertical = 6.dp),
                        )
                        Spacer(Modifier.width(4.dp))
                        Text(
                            "文件",
                            color = Color(0xFF5EEAD4),
                            fontSize = 14.sp,
                            modifier = Modifier
                                .padding(horizontal = 12.dp, vertical = 6.dp)
                                .clip(RoundedCornerShape(50))
                                .background(Color(0x335EEAD4))
                                .padding(horizontal = 10.dp, vertical = 2.dp),
                        )
                        Spacer(Modifier.weight(1f))
                        IconButton(onClick = onClose) {
                            Icon(Icons.Filled.Close, contentDescription = "关闭", tint = Color(0xFFA8B5C7))
                        }
                    }
                    Row(
                        modifier = Modifier.fillMaxWidth(),
                        verticalAlignment = Alignment.CenterVertically,
                    ) {
                        IconButton(
                            onClick = {
                                val parent = listing?.parent
                                if (!parent.isNullOrEmpty()) connection.files.browse(parent)
                                // A filesystem root has no parent; up then returns
                                // to the volume list the panel opened with.
                                else connection.files.browseRoots()
                            },
                            enabled = listing != null,
                        ) {
                            Icon(
                                Icons.Filled.ArrowUpward,
                                contentDescription = "上级文件夹",
                                tint = if (listing != null) Color(0xFFEEF3FA) else Color(0xFF4B5A6E),
                            )
                        }
                        Text(
                            listing?.path?.ifEmpty { "磁盘与文件夹" } ?: "正在读取…",
                            color = Color(0xFFEEF3FA),
                            fontSize = 12.sp,
                            maxLines = 1,
                            modifier = Modifier.weight(1f),
                        )
                        // The panel reopens where it was left, so a user who only
                        // wants another drive needs one tap instead of climbing
                        // out of a deep folder.
                        if (!listing?.path.isNullOrEmpty()) {
                            IconButton(onClick = { connection.files.browseRoots() }) {
                                Icon(
                                    Icons.Filled.Storage,
                                    contentDescription = "磁盘与文件夹",
                                    tint = Color(0xFFA8B5C7),
                                )
                            }
                        }
                        // The selection has a visible entry point: a long press
                        // works, but nothing on screen says so.
                        val hasFiles = listing?.entries.orEmpty().any { !it.dir }
                        // A folder can only be created inside a folder: the volume
                        // list has no destination path for the host.
                        val folder = listing?.path.orEmpty()
                        IconButton(
                            onClick = {
                                connection.files.clearNotice()
                                folderDraft = ""
                                newFolderOpen = true
                            },
                            enabled = canWrite && folder.isNotEmpty(),
                        ) {
                            Icon(
                                Icons.Filled.CreateNewFolder,
                                contentDescription = "新建文件夹",
                                tint = if (canWrite && folder.isNotEmpty()) {
                                    Color(0xFFA8B5C7)
                                } else {
                                    Color(0xFF4B5A6E)
                                },
                            )
                        }
                        IconButton(
                            onClick = {
                                if (selecting) {
                                    selecting = false
                                    selected = emptySet()
                                } else {
                                    selecting = true
                                }
                            },
                            enabled = hasFiles,
                        ) {
                            Icon(
                                if (selecting) Icons.Filled.Close else Icons.Filled.Checklist,
                                contentDescription = if (selecting) "取消多选" else "多选",
                                tint = when {
                                    selecting -> Color(0xFF5EEAD4)
                                    hasFiles -> Color(0xFFA8B5C7)
                                    else -> Color(0xFF4B5A6E)
                                },
                            )
                        }
                        IconButton(onClick = { connection.files.browse(listing?.path.orEmpty()) }) {
                            Icon(Icons.Filled.Refresh, contentDescription = "刷新", tint = Color(0xFFA8B5C7))
                        }
                    }
                    Box(Modifier.fillMaxWidth().height(1.dp).background(Color(0xFF3A4C62)))
                }

                Row(
                    modifier = Modifier
                        .fillMaxWidth()
                        .padding(vertical = 6.dp),
                    verticalAlignment = Alignment.CenterVertically,
                ) {
                    BrowseSearchField(query = query, onQueryChange = { query = it })
                    Spacer(Modifier.width(8.dp))
                    BrowseSortChip(sort) { next ->
                        sort = next
                        settings.setBrowseSort(next)
                    }
                    if (compact) {
                        IconButton(onClick = onClose, modifier = Modifier.size(32.dp)) {
                            Icon(
                                Icons.Filled.Close,
                                contentDescription = "关闭",
                                tint = Color(0xFFA8B5C7),
                                modifier = Modifier.size(18.dp),
                            )
                        }
                    }
                }

                if (compact) {
                    CompactFileMatches(
                        hint = when {
                            query.isBlank() -> "输入名称筛选这个文件夹。"
                            rows.isEmpty() -> "没有名称包含「${query.trim()}」的文件。"
                            else -> "匹配 ${rows.size} / ${entries.size} 项"
                        },
                        path = listing?.path?.ifEmpty { "磁盘与文件夹" } ?: "正在读取…",
                        rows = rows,
                        onEntry = { entry ->
                            focus.clearFocus()
                            keyboard?.hide()
                            if (entry.dir) {
                                connection.files.browse(entryPath(listing?.path.orEmpty(), entry))
                            } else {
                                connection.files.download(entry, listing?.path.orEmpty())
                            }
                        },
                    )
                    // Above the keyboard there is room for the field and the
                    // matches only; the keyboard's back arrow restores the rest.
                    return@Column
                }

                // Filtering and ordering are local: a big folder answers as
                // fast as the text arrives and the host's own order does not
                // matter. Folders stay first in both directions. (Computed
                // above the layout branch: the compact panel needs the same
                // rows before either shape is drawn.)

                if (selecting) {
                    // The bar sits above the list instead of replacing the
                    // upload button, so a selection never hides the queue.
                    Surface(color = Color(0xFF1E2938), shape = RoundedCornerShape(10.dp), modifier = Modifier.fillMaxWidth()) {
                        Row(
                            modifier = Modifier.padding(horizontal = 10.dp, vertical = 4.dp),
                            verticalAlignment = Alignment.CenterVertically,
                        ) {
                            Text(
                                "已选 ${selected.size} 项",
                                color = Color(0xFFEEF3FA),
                                fontSize = 12.sp,
                                modifier = Modifier.weight(1f),
                            )
                            TextButton(onClick = {
                                selected = BrowseSelection.selectAll(selected, rows)
                            }) { Text("全选", fontSize = 12.sp) }
                            TextButton(onClick = {
                                selecting = false
                                selected = emptySet()
                            }) { Text("取消", fontSize = 12.sp) }
                            Button(
                                onClick = {
                                    val queued = connection.files.download(
                                        BrowseSelection.chosen(entries, selected),
                                        listing?.path.orEmpty(),
                                    )
                                    if (queued > 0) {
                                        selecting = false
                                        selected = emptySet()
                                    }
                                },
                                enabled = selected.isNotEmpty(),
                                shape = RoundedCornerShape(50),
                                modifier = Modifier.height(34.dp),
                            ) {
                                Text("下载 ${selected.size} 项", fontSize = 12.sp)
                            }
                        }
                    }
                }
                if (rows.isEmpty() && listing != null) {
                    Text(
                        if (query.isBlank()) "这个文件夹是空的。"
                        else "没有名称包含「${query.trim()}」的文件。",
                        color = Color(0xFF6B7A90),
                        fontSize = 12.sp,
                        modifier = Modifier.padding(vertical = 20.dp),
                    )
                }
                if (query.isNotBlank() && rows.isNotEmpty()) {
                    Text(
                        "匹配 ${rows.size} / ${entries.size} 项",
                        color = Color(0xFF6B7A90),
                        fontSize = 10.sp,
                        modifier = Modifier.padding(bottom = 2.dp),
                    )
                }
                // A plain scroll column, not a LazyColumn: the whole tree is a
                // single folder, and a nested lazy list inside this modal layer
                // did not receive drag gestures reliably on the emulator.
                Column(
                    modifier = Modifier
                        .weight(1f)
                        .verticalScroll(rememberScrollState()),
                ) {
                    rows.forEach { entry ->
                        Row(
                            modifier = Modifier
                                .fillMaxWidth()
                                .combinedClickable(
                                    onClick = {
                                        focus.clearFocus()
                                        keyboard?.hide()
                                        when {
                                            selecting && !entry.dir ->
                                                selected = BrowseSelection.toggle(selected, entry)
                                            entry.dir -> connection.files.browse(
                                                entryPath(listing?.path.orEmpty(), entry),
                                            )
                                            else -> connection.files.download(
                                                entry, listing?.path.orEmpty(),
                                            )
                                        }
                                    },
                                    // Long press is the usual way into a
                                    // selection in a file list; the path-row
                                    // icon is there for the users who do not
                                    // guess it.
                                    onLongClick = {
                                        if (!entry.dir) {
                                            selecting = true
                                            selected = BrowseSelection.toggle(selected, entry)
                                        }
                                    },
                                )
                                .padding(vertical = 10.dp),
                            verticalAlignment = Alignment.CenterVertically,
                        ) {
                            if (selecting && !entry.dir) {
                                Icon(
                                    if (entry.name in selected) {
                                        Icons.Filled.CheckCircle
                                    } else {
                                        Icons.Filled.RadioButtonUnchecked
                                    },
                                    contentDescription = null,
                                    tint = if (entry.name in selected) {
                                        Color(0xFF5EEAD4)
                                    } else {
                                        Color(0xFF6B7A90)
                                    },
                                    modifier = Modifier.size(20.dp),
                                )
                                Spacer(Modifier.width(6.dp))
                            }
                            Icon(
                                if (entry.dir) Icons.Filled.Folder else Icons.Filled.InsertDriveFile,
                                contentDescription = null,
                                tint = if (entry.dir) Color(0xFF5EEAD4) else Color(0xFFA8B5C7),
                                modifier = Modifier.size(20.dp),
                            )
                            Column(
                                modifier = Modifier
                                    .weight(1f)
                                    .padding(start = 10.dp),
                            ) {
                                Text(
                                    entry.name,
                                    color = Color(0xFFEEF3FA),
                                    fontSize = 14.sp,
                                    maxLines = 1,
                                )
                                Text(
                                    if (entry.dir) "文件夹" else formatBytes(entry.size),
                                    color = Color(0xFFA8B5C7),
                                    fontSize = 11.sp,
                                )
                            }
                            if (!entry.dir && !selecting) {
                                IconButton(
                                    onClick = {
                                        connection.files.download(
                                            entry, listing?.path.orEmpty(),
                                        )
                                    },
                                ) {
                                    Icon(
                                        Icons.Filled.Download,
                                        contentDescription = "下载",
                                        tint = Color(0xFF5EEAD4),
                                    )
                                }
                            }
                        }
                    }
                }

                if (tasks.isNotEmpty()) {
                    Box(Modifier.fillMaxWidth().height(1.dp).background(Color(0xFF3A4C62)))
                    // The queue box is ~3 rows tall, so a transfer started from
                    // the list lands below the fold. Say how many there are and
                    // follow the newest row; progress updates alone do not move
                    // the list, so reading an older row stays possible.
                    Row(
                        modifier = Modifier.fillMaxWidth(),
                        verticalAlignment = Alignment.CenterVertically,
                    ) {
                        Text(
                            TransferQueue.header(tasks),
                            color = Color(0xFFA8B5C7),
                            fontSize = 11.sp,
                            maxLines = 1,
                            overflow = TextOverflow.Ellipsis,
                            modifier = Modifier
                                .weight(1f)
                                .padding(top = 6.dp, bottom = 2.dp),
                        )
                        // Only while something can actually be stopped: a row
                        // that has already finished keeps its 清除记录 at the
                        // bottom instead. A plain clickable Text, not a
                        // TextButton: the button's minimum width and padding
                        // squeezed the label out of a long header line (a batch
                        // makes 「传输任务 · 12 · 进行中 1 · 等待 9」 long).
                        if (TransferQueue.activeCount(tasks) > 0) {
                            Text(
                                "全部取消",
                                color = Color(0xFFFF8F87),
                                fontSize = 11.sp,
                                maxLines = 1,
                                softWrap = false,
                                modifier = Modifier
                                    .padding(start = 8.dp)
                                    .clickable { cancelAllOpen = true }
                                    .padding(horizontal = 6.dp, vertical = 6.dp),
                            )
                        }
                    }
                    val tasksScroll = rememberScrollState()
                    val newest = tasks.lastOrNull()
                    LaunchedEffect(newest?.id, newest?.status, tasksScroll.maxValue) {
                        tasksScroll.scrollTo(tasksScroll.maxValue)
                    }
                    Column(
                        modifier = Modifier
                            .heightIn(max = 150.dp)
                            .verticalScroll(tasksScroll),
                    ) {
                        tasks.forEach { task ->
                            TaskRow(
                                task = task,
                                onCancel = { connection.files.cancel(task.id) },
                                // A failed row keeps the request it started
                                // with, so the retry is one tap here instead
                                // of finding the file in the browser again.
                                onRetry = { connection.files.retry(task.id) },
                                // A finished download is already on the
                                // phone; the viewer is one tap, not a trip
                                // through the file manager.
                                onOpen = { connection.files.open(task.id) },
                            )
                        }
                    }
                }
                if (notice.isNotEmpty()) {
                    Text(
                        notice,
                        color = Color(0xFF5EEAD4),
                        fontSize = 11.sp,
                        maxLines = 2,
                        modifier = Modifier.padding(vertical = 4.dp),
                    )
                }
                Row(
                    modifier = Modifier.fillMaxWidth(),
                    verticalAlignment = Alignment.CenterVertically,
                ) {
                    Button(
                        onClick = {
                            uploadDest = UploadTarget.destFor(listing)
                            picker.launch(arrayOf("*/*"))
                        },
                        shape = RoundedCornerShape(50),
                        enabled = canWrite,
                        modifier = Modifier.weight(1f).height(42.dp),
                    ) {
                        Icon(Icons.Filled.UploadFile, contentDescription = null, modifier = Modifier.size(18.dp))
                        Spacer(Modifier.width(8.dp))
                        // Inside a folder the upload goes there, so the button
                        // says so; on the volume list there is no folder yet
                        // and the host picks its own download folder.
                        val target = UploadTarget.destFor(listing)
                        Text(
                            if (target.isNotEmpty()) "上传到此文件夹 · 可多选" else "上传文件 · 可多选",
                            fontSize = 14.sp,
                        )
                    }
                    if (tasks.any { !it.active }) {
                        TextButton(onClick = { connection.files.clearFinished() }) {
                            Text("清除记录", fontSize = 12.sp)
                        }
                    }
                }
            }
        }
    }

    // The dialog is its own window: it can sit beside the panel page and keeps
    // the folder on screen visible behind it.
    if (newFolderOpen) {
        val typed = folderDraft.trim()
        val reason = NewFolder.invalidReason(typed)
        val target = listing?.path.orEmpty()
        AlertDialog(
            onDismissRequest = { newFolderOpen = false },
            title = { Text("新建文件夹") },
            text = {
                Column {
                    OutlinedTextField(
                        value = folderDraft,
                        onValueChange = { folderDraft = it },
                        singleLine = true,
                        label = { Text("文件夹名称") },
                        isError = folderDraft.isNotEmpty() && reason != null,
                    )
                    // The host would clean a bad name into a different folder;
                    // say why instead, before anything is sent.
                    if (folderDraft.isNotEmpty() && reason != null) {
                        Text(
                            reason,
                            color = Color(0xFFFF8F87),
                            fontSize = 12.sp,
                            modifier = Modifier.padding(top = 6.dp),
                        )
                    }
                    if (target.isNotEmpty()) {
                        Text(
                            "创建在 $target",
                            color = Color(0xFFA8B5C7),
                            fontSize = 11.sp,
                            maxLines = 2,
                            modifier = Modifier.padding(top = 8.dp),
                        )
                    }
                }
            },
            confirmButton = {
                TextButton(
                    enabled = reason == null,
                    onClick = {
                        connection.files.createFolder(typed, target)
                        newFolderOpen = false
                    },
                ) { Text("创建") }
            },
            dismissButton = {
                TextButton(onClick = { newFolderOpen = false }) { Text("取消") }
            },
        )
    }

    if (cancelAllOpen) {
        val active = TransferQueue.activeCount(tasks)
        AlertDialog(
            onDismissRequest = { cancelAllOpen = false },
            title = { Text("取消全部传输？") },
            text = {
                Text(
                    if (active > 0) TransferQueue.cancelSummary(tasks) else "队列里已经没有进行中的传输了。",
                    color = Color(0xFFA8B5C7),
                    fontSize = 13.sp,
                )
            },
            confirmButton = {
                TextButton(
                    enabled = active > 0,
                    onClick = {
                        val stopped = connection.files.cancelAll()
                        connection.files.showNotice(
                            if (stopped > 0) "已取消 $stopped 个传输。" else "队列里没有传输。",
                        )
                        cancelAllOpen = false
                    },
                ) { Text("全部取消", color = Color(0xFFFF8F87)) }
            },
            dismissButton = {
                TextButton(onClick = { cancelAllOpen = false }) {
                    Text(if (active > 0) "继续传输" else "知道了")
                }
            },
        )
    }
}

@Composable
private fun RowScope.BrowseSearchField(query: String, onQueryChange: (String) -> Unit) {
    Row(
        modifier = Modifier
            .weight(1f)
            .height(38.dp)
            .clip(RoundedCornerShape(50))
            .background(Color(0xFF1E2938))
            .border(1.dp, Color(0xFF3A4C62), RoundedCornerShape(50))
            .padding(horizontal = 12.dp),
        verticalAlignment = Alignment.CenterVertically,
    ) {
        Icon(
            Icons.Filled.Search,
            contentDescription = null,
            tint = Color(0xFFA8B5C7),
            modifier = Modifier.size(16.dp),
        )
        Spacer(Modifier.width(8.dp))
        BasicTextField(
            value = query,
            onValueChange = onQueryChange,
            singleLine = true,
            textStyle = TextStyle(color = Color(0xFFEEF3FA), fontSize = 13.sp),
            cursorBrush = SolidColor(Color(0xFF5EEAD4)),
            keyboardOptions = KeyboardOptions(imeAction = ImeAction.Search),
            decorationBox = { inner ->
                Box(contentAlignment = Alignment.CenterStart) {
                    if (query.isEmpty()) {
                        Text("搜索当前文件夹", color = Color(0xFF6B7A90), fontSize = 13.sp)
                    }
                    inner()
                }
            },
            modifier = Modifier.weight(1f),
        )
        if (query.isNotEmpty()) {
            IconButton(onClick = { onQueryChange("") }, modifier = Modifier.size(26.dp)) {
                Icon(
                    Icons.Filled.Close,
                    contentDescription = "清除搜索",
                    tint = Color(0xFFA8B5C7),
                    modifier = Modifier.size(14.dp),
                )
            }
        }
    }
}

/// The folder order. Two states only, so the chip itself flips them instead
/// of opening a menu; its label is the current order.
@Composable
private fun BrowseSortChip(sort: BrowseSort, onToggle: (BrowseSort) -> Unit) {
    Row(
        modifier = Modifier
            .height(34.dp)
            .clip(RoundedCornerShape(50))
            .background(Color(0xFF1E2938))
            .border(1.dp, Color(0xFF3A4C62), RoundedCornerShape(50))
            .clickable { onToggle(sort.toggled()) }
            .padding(horizontal = 12.dp),
        verticalAlignment = Alignment.CenterVertically,
    ) {
        Text(sort.label, color = Color(0xFFA8B5C7), fontSize = 11.sp)
    }
}

@Composable
private fun ColumnScope.CompactFileMatches(
    hint: String,
    path: String,
    rows: List<RemoteEntry>,
    onEntry: (RemoteEntry) -> Unit,
) {
    // A landscape window with the keyboard up leaves ~110 dp, which is not
    // enough for a title row, a path row and a readable list at once. While
    // typing, filtering is the only thing happening, so the panel keeps the
    // field, the match count and the matches -- side by side, because width is
    // the one dimension landscape has -- until the keyboard is put away.
    Spacer(Modifier.height(2.dp))
    Row(modifier = Modifier.fillMaxWidth().weight(1f)) {
        Column(modifier = Modifier.weight(0.45f)) {
            Text(
                hint,
                color = Color(0xFFA8B5C7),
                fontSize = 11.sp,
                maxLines = 2,
            )
            Text(
                path,
                color = Color(0xFF6B7A90),
                fontSize = 10.sp,
                maxLines = 1,
                overflow = TextOverflow.Ellipsis,
                modifier = Modifier.padding(top = 3.dp),
            )
        }
        Spacer(Modifier.width(14.dp))
        Column(
            modifier = Modifier.weight(0.55f).verticalScroll(rememberScrollState()),
        ) {
            rows.forEach { entry ->
                Row(
                    modifier = Modifier
                        .fillMaxWidth()
                        .clickable { onEntry(entry) }
                        .padding(vertical = 5.dp),
                    verticalAlignment = Alignment.CenterVertically,
                ) {
                    Icon(
                        if (entry.dir) Icons.Filled.Folder else Icons.Filled.InsertDriveFile,
                        contentDescription = null,
                        tint = if (entry.dir) Color(0xFF5EEAD4) else Color(0xFFA8B5C7),
                        modifier = Modifier.size(16.dp),
                    )
                    Text(
                        entry.name,
                        color = Color(0xFFEEF3FA),
                        fontSize = 12.sp,
                        maxLines = 1,
                        overflow = TextOverflow.Ellipsis,
                        modifier = Modifier.weight(1f).padding(start = 8.dp),
                    )
                    if (!entry.dir) {
                        Text(
                            formatBytes(entry.size),
                            color = Color(0xFFA8B5C7),
                            fontSize = 10.sp,
                            modifier = Modifier.padding(start = 6.dp),
                        )
                    }
                }
            }
        }
    }
}

@Composable
private fun TaskRow(
    task: TransferTask,
    onCancel: () -> Unit,
    onRetry: () -> Unit,
    onOpen: () -> Unit,
) {
    Row(
        modifier = Modifier.fillMaxWidth().padding(vertical = 6.dp),
        verticalAlignment = Alignment.CenterVertically,
    ) {
        Icon(
            if (task.kind == TransferKind.UPLOAD) Icons.Filled.UploadFile else Icons.Filled.Download,
            contentDescription = null,
            tint = when (task.status) {
                TransferStatus.FAILED -> Color(0xFFFF8F87)
                TransferStatus.DONE -> Color(0xFF5EEAD4)
                else -> Color(0xFFA8B5C7)
            },
            modifier = Modifier.size(18.dp),
        )
        Column(
            modifier = Modifier
                .weight(1f)
                .padding(horizontal = 10.dp),
        ) {
            Text(
                task.name,
                color = Color(0xFFEEF3FA),
                fontSize = 12.sp,
                maxLines = 1,
            )
            Text(
                buildString {
                    append(
                        when (task.status) {
                            TransferStatus.QUEUED -> "排队中"
                            TransferStatus.RUNNING -> runningProgress(task)
                            TransferStatus.DONE -> task.detail.ifBlank { "已完成" }
                            TransferStatus.FAILED -> task.detail.ifBlank { "失败" }
                            TransferStatus.CANCELLED -> "已取消"
                        },
                    )
                },
                color = if (task.status == TransferStatus.FAILED) Color(0xFFFF8F87) else Color(0xFFA8B5C7),
                fontSize = 11.sp,
                maxLines = 2,
            )
            if (task.active) {
                LinearProgressIndicator(
                    progress = { task.percent / 100f },
                    modifier = Modifier
                        .fillMaxWidth()
                        .height(3.dp)
                        .padding(top = 3.dp),
                    color = Color(0xFF5EEAD4),
                    trackColor = Color(0xFF283649),
                )
            }
        }
        if (task.active) {
            TextButton(onClick = onCancel) { Text("取消", fontSize = 11.sp) }
        } else if (task.retryable) {
            TextButton(onClick = onRetry) {
                Text("重试", fontSize = 11.sp, color = Color(0xFF5EEAD4))
            }
        } else if (task.openable) {
            TextButton(onClick = onOpen) {
                Text("打开", fontSize = 11.sp, color = Color(0xFF5EEAD4))
            }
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
    snapshot: SessionSnapshot,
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
    val context = LocalContext.current
    // One view for the life of the session: recomposition must not recreate
    // the texture (a new SurfaceTexture restarts the decoder chain).
    val videoView = remember { TextureView(context) }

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

    /// Keep the picture the phone is showing, so the next launch of this host
    /// can paint it while the decoder starts. A texture that never decoded a
    /// stream frame reads back black, which would replace a good snapshot.
    fun captureSnapshot(reason: String) {
        val painted = connection.stats.value.streamPainted
        if (painted <= 0L) {
            android.util.Log.i("MolinkSession", "snapshot skip ($reason): no stream frame yet")
            return
        }
        val picture = runCatching { videoView.bitmap }.getOrNull()
        if (picture == null) {
            android.util.Log.i("MolinkSession", "snapshot skip ($reason): texture gave no bitmap")
            return
        }
        android.util.Log.i("MolinkSession", "snapshot capture ($reason) ${picture.width}x${picture.height}")
        snapshot.save(picture)
    }

    // ON_PAUSE is the last moment the texture still has its picture: by
    // ON_STOP the window is gone and getBitmap() reads back black. The
    // observer runs before the process can be reclaimed in the background.
    val lifecycleOwner = LocalLifecycleOwner.current
    DisposableEffect(lifecycleOwner, videoView) {
        val observer = LifecycleEventObserver { _, event ->
            if (event == Lifecycle.Event.ON_PAUSE) captureSnapshot("paused")
        }
        lifecycleOwner.lifecycle.addObserver(observer)
        onDispose {
            lifecycleOwner.lifecycle.removeObserver(observer)
            // Leaving the session page tears the texture down before Compose
            // disposes this panel, so this read usually finds no bitmap. The
            // periodic sample below is what keeps the home card current.
            captureSnapshot("left page")
        }
    }
    // Sample while the picture is alive: navigating to the home page (the
    // toolbar arrow or system back) disposes the AndroidView without ever
    // pausing the activity, and a TextureView read after that returns null.
    // Five seconds old is what the card shows at worst, and the readback plus
    // a JPEG on the writer thread cost next to nothing at this cadence.
    LaunchedEffect(videoView) {
        while (true) {
            delay(5_000)
            if (lifecycleOwner.lifecycle.currentState.isAtLeast(Lifecycle.State.RESUMED)) {
                captureSnapshot("periodic")
            }
        }
    }

    AndroidView(
        modifier = modifier,
        factory = {
            videoView.apply {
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
