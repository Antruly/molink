package com.molink.app.transfer

import android.content.ActivityNotFoundException
import android.content.ContentResolver
import android.content.Context
import android.content.Intent
import android.net.Uri
import android.os.Environment
import android.os.SystemClock
import android.provider.OpenableColumns
import android.util.Log
import androidx.core.content.FileProvider
import com.molink.app.net.ClipboardPull
import com.molink.app.net.HostClipboardFile
import com.molink.app.net.Molk
import com.molink.app.store.BrowseHistory
import com.molink.app.store.BrowseMemory
import kotlinx.coroutines.CoroutineScope
import kotlinx.coroutines.Dispatchers
import kotlinx.coroutines.Job
import kotlinx.coroutines.SupervisorJob
import kotlinx.coroutines.channels.Channel
import kotlinx.coroutines.delay
import kotlinx.coroutines.flow.MutableStateFlow
import kotlinx.coroutines.flow.StateFlow
import kotlinx.coroutines.flow.asStateFlow
import kotlinx.coroutines.flow.update
import kotlinx.coroutines.launch
import kotlinx.coroutines.withTimeoutOrNull
import org.json.JSONArray
import org.json.JSONObject
import java.io.File
import java.io.FileOutputStream
import java.io.OutputStream
import java.nio.ByteBuffer
import java.nio.ByteOrder
import java.util.concurrent.atomic.AtomicLong

/// One row of a host folder listing.
data class RemoteEntry(
    val name: String,
    val dir: Boolean,
    val size: Long,
    /// Absolute host path; only volume roots carry one in the wire format,
    /// the rest are joined against the displayed folder.
    val path: String = "",
)

data class RemoteListing(
    val path: String,
    val parent: String,
    val home: String,
    val entries: List<RemoteEntry>,
)

enum class TransferKind { DOWNLOAD, UPLOAD }

enum class TransferStatus { QUEUED, RUNNING, DONE, FAILED, CANCELLED }

data class TransferTask(
    val id: Long,
    val kind: TransferKind,
    val name: String,
    val size: Long,
    val done: Long,
    val status: TransferStatus,
    val detail: String = "",
    /// Local URI of a finished download (MediaStore row on Android 10+, a
    /// FileProvider URI on older releases). Empty for uploads and for rows
    /// with no file behind them, so 打开 can be offered only when it works.
    val openUri: String = "",
    /// The host clipboard file this row came from (`clipboard-pull` id), 0 for
    /// an ordinary download or upload. The clipboard panel matches its rows by
    /// this id, so a download can show its progress where it was started.
    val sourceId: Int = 0,
    /// Smoothed bytes per second while the row is running, 0 until the second
    /// progress reading arrives. Kept on the row so the panel does not need a
    /// timer of its own to turn progress into a speed.
    val rateBps: Long = 0,
    /// The progress reading `rateBps` was computed from. Bookkeeping for the
    /// next sample; only a running row carries one.
    val sample: TransferRate.Sample? = null,
) {
    val active: Boolean get() = status == TransferStatus.QUEUED || status == TransferStatus.RUNNING

    /// A failed row keeps its request until the row is cleared or the transfer
    /// succeeds, so only a failure can be offered 重试.
    val retryable: Boolean get() = status == TransferStatus.FAILED

    /// A download that reached 100% and has a local file. Opening is a phone
    /// action, not a host one: the file already sits in Download/moLink.
    val openable: Boolean
        get() = status == TransferStatus.DONE &&
            kind == TransferKind.DOWNLOAD &&
            openUri.isNotEmpty()

    val percent: Int
        get() = when {
            status == TransferStatus.DONE -> 100
            size <= 0L -> 0
            else -> ((done.coerceAtMost(size) * 100) / size).toInt()
        }
}

/// Uploads and downloads over the session socket.
///
/// The host speaks the same protocol the web client uses: JSON `file` actions
/// on the control channel (`browse`/`request`/`pull`, `offer`/`complete`) and
/// binary `file_data` packets for the bytes. Downloads are pull-driven (one
/// `pull` per chunk), uploads run a small window ahead of the host's
/// `file-ack`. One transfer runs at a time and the rest wait in a queue, so
/// progress is honest and a phone's radio does not interleave two streams.
class FileTransfer(
    context: Context,
    /// The address this session was dialled with. The panel remembers the
    /// folder it was last showing per host, so reopening it lands there
    /// instead of at the volume list.
    private val address: String,
    private val sendJson: (JSONObject) -> Boolean,
    private val sendBinary: (ByteArray) -> Boolean,
) {
    private val appContext = context.applicationContext
    private val resolver: ContentResolver = appContext.contentResolver
    private val scope = CoroutineScope(SupervisorJob() + Dispatchers.IO)
    private val lock = Any()

    private val browseHistory = BrowseHistory(appContext)
    /// Non-empty while the panel is opening the remembered folder. A failed
    /// answer then falls back to the volume list; without it a folder that
    /// disappeared on the host would leave the panel on an error page.
    /// Written by the UI thread, read by the socket thread when the answer
    /// lands.
    @Volatile
    private var restoring: String = ""
    /// True while the fallback sentence is on screen; the next user browse
    /// clears it. Set on the socket thread, cleared by the panel.
    @Volatile
    private var staleNotice = false

    /// A 新建文件夹 request that has been sent but not answered. The host's
    /// `mkdir` reply carries no id, so one request is tracked at a time; matching
    /// the answer only by `action` would let an unrelated old reply rename a
    /// folder the user just asked for.
    private data class PendingFolder(
        val request: Long,
        val name: String,
        val dest: String,
    )
    private val folderRequests = AtomicLong(1)
    private var pendingFolder: PendingFolder? = null

    private val _listing = MutableStateFlow<RemoteListing?>(null)
    val listing: StateFlow<RemoteListing?> = _listing.asStateFlow()

    private val _tasks = MutableStateFlow<List<TransferTask>>(emptyList())
    val tasks: StateFlow<List<TransferTask>> = _tasks.asStateFlow()

    /// Last thing worth telling the user outside the task rows ("已保存到…").
    private val _notice = MutableStateFlow("")
    val notice: StateFlow<String> = _notice.asStateFlow()

    /// Progress of a "send phone files to the host clipboard" pick. The upload
    /// rows themselves live in the ordinary task list; this state only says how
    /// far the pick got and how the host answered the final `clipboard-set`.
    private val _clipboardSend = MutableStateFlow(ClipboardSendState())
    val clipboardSend: StateFlow<ClipboardSendState> = _clipboardSend.asStateFlow()

    /// Set by the session: returns the reason the current link may not carry a
    /// transfer (仅 Wi-Fi 传文件 on cellular), or null when it may. Checked
    /// before a task is queued, so nothing is half-started and then dropped.
    var transferGuard: (() -> String?)? = null

    private sealed class Work(val localId: Long) {
        class Download(
            localId: Long,
            val remotePath: String,
            val name: String,
            val size: Long,
        ) : Work(localId)

        class Upload(
            localId: Long,
            val uri: Uri,
            val name: String,
            val size: Long,
            val resume: String,
            /// Absolute host folder the user was browsing when the file was
            /// picked. Empty keeps the host's own layout (device/day folder
            /// under its download root).
            val dest: String,
        ) : Work(localId)

        /// A file taken off the host's clipboard by `(id, offset, length)`.
        /// Nothing is asked of the host's file system: the host re-reads its
        /// own clipboard for every range.
        class Clipboard(
            localId: Long,
            val hostId: Int,
            val name: String,
            val size: Long,
        ) : Work(localId)
    }

    private val queue = ArrayDeque<Work>()
    /// Finished tasks keep their request so a failure can be retried from the
    /// queue row without browsing to the file again. Entries leave when the
    /// task succeeds or its row is cleared.
    private val retryable = HashMap<Long, Work>()
    private var active: Work? = null
    private var activeHostId = 0
    private var downloadSink: DownloadSink? = null
    private var uploadJob: Job? = null
    /// Bytes the host has confirmed for the running upload. The sender stays
    /// at most UPLOAD_WINDOW_CHUNKS ahead so a slow link cannot pile the whole
    /// file into the socket.
    private var uploadAcked = 0L
    /// Set by `file-nack` only. A plain un-acked stretch is normal (acks are
    /// batched), so `uploadAcked < sent` alone must never rewind the stream.
    private var uploadNacked = false
    private val uploadAck = Channel<Unit>(Channel.CONFLATED)
    private val chunkQueue = Channel<IncomingChunk>(Channel.UNLIMITED)
    /// `0x18` answers to the clipboard pull that is running. The pull asks for
    /// one range at a time, so the channel only ever holds the reply it waits
    /// for (and possibly a stale one drained when a new pull starts).
    private val clipboardReplies = Channel<ClipboardReply>(Channel.UNLIMITED)
    private var clipboardJob: Job? = null
    /// The pick currently uploading for the host's clipboard. Set when the
    /// selection is queued and cleared when the last file settles (or the link
    /// drops), so a second pick cannot fold its paths into the first one.
    private var clipboardPick: ClipboardBatch? = null
    private val nextTaskId = AtomicLong(1)

    init {
        // One writer: chunks arrive on the socket thread but must reach the
        // output stream in wire order, and each write is followed by the next
        // `pull` so the host keeps sending.
        scope.launch {
            for (chunk in chunkQueue) {
                try {
                    writeChunk(chunk)
                } catch (e: Exception) {
                    Log.w(TAG, "download write failed: ${e.message}")
                    failActive("写入失败：${e.message ?: "存储不可用"}")
                }
            }
        }
    }

    // ---- commands from the UI -------------------------------------------------

    fun browse(path: String) {
        // The fallback sentence belongs to the page it landed on. Once the user
        // navigates again it is no longer true, so it must not hang over a
        // folder they opened themselves.
        if (staleNotice) {
            staleNotice = false
            if (_notice.value == NOTICE_STALE_BROWSE) _notice.value = ""
        }
        requestBrowse(path)
    }

    private fun requestBrowse(path: String) {
        val message = JSONObject()
            .put("type", "file")
            .put("action", "browse")
            .put("path", path)
        if (!sendJson(message)) {
            _notice.value = NOTICE_NO_LINK
        }
    }

    /// Opens the folder this host's panel last showed. The panel calls this
    /// instead of `browse("")` so the user does not walk the same path down
    /// every day; a host that has never been browsed still gets the roots.
    fun browseRemembered() {
        val saved = browseHistory.remembered(address)
        val start = BrowseMemory.startPath(saved)
        restoring = start
        Log.i(TAG, "browse restore address=$address path=${start.ifEmpty { "<roots>" }}")
        browse(start)
    }

    /// The volume list the panel opens with. The host treats an empty path as
    /// "list my disks and shortcuts", which is also the only way back once a
    /// filesystem root ("/", "C:\") has no parent to climb to.
    fun browseRoots() = browse("")

    /// Clears the last sentence under the list. Opening 新建文件夹 does it, so
    /// an earlier refusal ("无法创建文件夹：…") does not sit behind a dialog
    /// about a different folder name.
    fun clearNotice() {
        _notice.value = ""
    }

    /// One line for the panel outside the task rows — the queue's 全部取消
    /// reports how many transfers it actually stopped here.
    fun showNotice(text: String) {
        _notice.value = text
    }

    /// Creates a folder under the folder the panel is showing. The host takes
    /// the name as a path relative to `dest`; the volume list has no `dest`, so
    /// the caller must not offer this there. The answer is not matched by an id
    /// (the host sends none), so `pendingFolder` keeps the name for the notice
    /// and the re-list.
    fun createFolder(name: String, dest: String) {
        val folder = NewFolder.name(name)
        NewFolder.invalidReason(folder)?.let {
            _notice.value = it
            return
        }
        if (dest.isBlank()) {
            _notice.value = "请先打开一个文件夹，再在里面新建。"
            return
        }
        val request = folderRequests.getAndIncrement()
        synchronized(lock) { pendingFolder = PendingFolder(request, folder, dest) }
        val message = JSONObject()
            .put("type", "file")
            .put("action", "mkdir")
            .put("path", folder)
            .put("dest", dest)
        if (!sendJson(message)) {
            synchronized(lock) { pendingFolder = null }
            _notice.value = NOTICE_NO_LINK
            return
        }
        Log.i(TAG, "mkdir name=$folder dest=$dest sent=true")
        scope.launch {
            delay(MKDIR_TIMEOUT_MS)
            val stale = synchronized(lock) {
                if (pendingFolder?.request == request) {
                    pendingFolder = null
                    true
                } else {
                    false
                }
            }
            if (stale) _notice.value = "主机没有确认新建文件夹，点刷新确认是否已创建。"
        }
    }

    fun download(entry: RemoteEntry, folder: String) {
        if (entry.dir) return
        transferGuard?.invoke()?.let { blocked ->
            _notice.value = blocked
            return
        }
        val path = entry.path.ifEmpty { joinPath(folder, entry.name) }
        enqueue(Work.Download(nextTaskId.getAndIncrement(), path, entry.name, entry.size))
    }

    /// Queues several files from the folder on screen in one action. The
    /// Wi-Fi/transfer guard is asked once for the whole batch: a refusal must
    /// not half-queue a selection. Returns how many files entered the queue,
    /// so the panel knows whether to leave selection mode.
    fun download(entries: List<RemoteEntry>, folder: String): Int {
        val files = entries.filter { !it.dir }
        if (files.isEmpty()) return 0
        transferGuard?.invoke()?.let { blocked ->
            _notice.value = blocked
            return 0
        }
        for (entry in files) {
            val path = entry.path.ifEmpty { joinPath(folder, entry.name) }
            enqueue(Work.Download(nextTaskId.getAndIncrement(), path, entry.name, entry.size))
        }
        Log.i(TAG, "download batch queued=${files.size} folder=$folder")
        DownloadBatch.notice(files.size)?.let { _notice.value = it }
        return files.size
    }

    /// Takes one file off the host's clipboard into `Download/moLink`.
    ///
    /// Nothing on the host is asked to package it: the phone pulls 256 KiB
    /// ranges by `(id, offset)` and the host re-reads its clipboard for every
    /// range, so a copy that changed under the transfer ends as a refusal
    /// rather than a truncated file.
    fun downloadClipboardFile(file: HostClipboardFile) {
        if (!file.pullable) {
            _notice.value = "这个剪贴板文件没有可用的内容。"
            return
        }
        transferGuard?.invoke()?.let { blocked ->
            _notice.value = blocked
            return
        }
        enqueue(
            Work.Clipboard(
                nextTaskId.getAndIncrement(),
                file.id,
                file.name,
                file.size,
            ),
        )
    }

    fun upload(uri: Uri) = upload(listOf(uri))

    /// Queue a whole picker selection. Files keep the order the picker
    /// returned them and run one after another like every other transfer; a
    /// file whose size cannot be read is skipped and counted instead of
    /// aborting the rest of the choice. @p dest is the host folder being
    /// browsed when the picker opened, so the files land where the user was
    /// looking; an empty value keeps the host's own per-day folder.
    fun upload(uris: List<Uri>, dest: String = "") {
        if (uris.isEmpty()) return
        transferGuard?.invoke()?.let { blocked ->
            _notice.value = blocked
            return
        }
        val target = dest.trim()
        scope.launch {
            var queued = 0
            var skipped = 0
            for (uri in uris) {
                val meta = readMeta(uri)
                if (meta == null) {
                    skipped++
                    continue
                }
                enqueue(
                    Work.Upload(
                        nextTaskId.getAndIncrement(), uri, meta.first, meta.second,
                        resume = "android|${meta.first}|${meta.second}",
                        dest = target,
                    ),
                )
                queued++
            }
            Log.i(
                TAG,
                "upload batch picked=${uris.size} queued=$queued skipped=$skipped dest=$target",
            )
            UploadBatch.notice(queued, skipped, UploadTarget.folderName(target))
                ?.let { _notice.value = it }
        }
    }

    /// Queue one pick of phone files for the host's clipboard.
    ///
    /// The host can only put real files on its file clipboard, so each pick is
    /// uploaded first (the ordinary queue, with progress, cancel and the 仅 Wi-Fi
    /// guard), and the absolute paths it reports back are sent in one
    /// `clipboard-set`. That is the same two-step the desktop web client uses:
    /// upload, then point the host's clipboard at the result.
    fun sendFilesToClipboard(uris: List<Uri>) {
        if (uris.isEmpty()) return
        transferGuard?.invoke()?.let { blocked ->
            _notice.value = blocked
            _clipboardSend.value = ClipboardSendState(message = blocked, failed = true)
            return
        }
        if (synchronized(lock) { clipboardPick != null }) {
            _clipboardSend.value = _clipboardSend.value.copy(
                message = "上一批文件还没传到主机，等它结束后再试。",
                failed = true,
            )
            return
        }
        scope.launch {
            val works = mutableListOf<Work.Upload>()
            var skipped = 0
            for (uri in uris) {
                val meta = readMeta(uri)
                if (meta == null) {
                    skipped++
                    continue
                }
                works += Work.Upload(
                    nextTaskId.getAndIncrement(), uri, meta.first, meta.second,
                    resume = "android|${meta.first}|${meta.second}",
                    dest = "",
                )
            }
            if (works.isEmpty()) {
                Log.i(TAG, "clipboard send picked=${uris.size} queued=0 skipped=$skipped")
                _clipboardSend.value = ClipboardSendState(
                    message = "选中的文件都读不出来，没能发送到主机剪贴板。",
                    failed = true,
                )
                return@launch
            }
            synchronized(lock) { clipboardPick = ClipboardBatch(works.map { it.localId }) }
            _clipboardSend.value = ClipboardSendState(
                running = true,
                total = works.size,
                message = if (skipped > 0) "另有 $skipped 个文件读不出来，已跳过。" else "",
            )
            works.forEach { enqueue(it) }
            Log.i(TAG, "clipboard send picked=${uris.size} queued=${works.size} skipped=$skipped")
        }
    }

    fun cancel(taskId: Long) {
        synchronized(lock) {
            val queued = queue.firstOrNull { it.localId == taskId }
            if (queued != null) {
                queue.remove(queued)
                finishTask(taskId, TransferStatus.CANCELLED, "已取消")
                settleClipboard(taskId, null)
                return
            }
            val work = active
            if (work != null && work.localId == taskId) {
                if (activeHostId > 0) {
                    sendJson(
                        JSONObject().put("type", "file")
                            .put("action", "cancel").put("id", activeHostId),
                    )
                }
                dropActive()
                finishTask(taskId, TransferStatus.CANCELLED, "已取消")
                settleClipboard(taskId, null)
                pump()
            }
        }
    }

    /// Drops every task this session still has queued or running. A batch
    /// download of twenty files makes one mis-tap cost twenty cancels, so the
    /// queue header offers this as one action. The running one also tells the
    /// host to cancel by the id it was given, so the host stops sending rather
    /// than noticing the file disappear; a half-written download is deleted.
    fun cancelAll(): Int {
        synchronized(lock) {
            var count = 0
            while (queue.isNotEmpty()) {
                val waiting = queue.removeFirst()
                finishTask(waiting.localId, TransferStatus.CANCELLED, "已取消")
                settleClipboard(waiting.localId, null)
                count++
            }
            val work = active
            if (work != null) {
                if (activeHostId > 0) {
                    sendJson(
                        JSONObject().put("type", "file")
                            .put("action", "cancel").put("id", activeHostId),
                    )
                }
                dropActive()
                finishTask(work.localId, TransferStatus.CANCELLED, "已取消")
                settleClipboard(work.localId, null)
                count++
            }
            if (count > 0) {
                Log.i(TAG, "cancel all tasks=$count")
                pump()
            }
            return count
        }
    }

    /// Re-queues a failed task with the request it started with, so a dropped
    /// link does not cost the user a second trip through the browser. The
    /// network guard is re-checked here: a retry tapped on cellular must be
    /// refused exactly like the first attempt was.
    fun retry(taskId: Long) {
        transferGuard?.invoke()?.let { blocked ->
            _notice.value = blocked
            return
        }
        synchronized(lock) {
            val work = retryable[taskId] ?: return
            val task = _tasks.value.firstOrNull { it.id == taskId } ?: return
            if (task.status != TransferStatus.FAILED) return
            if (active?.localId == taskId || queue.any { it.localId == taskId }) return
            Log.i(TAG, "retry task=$taskId name=${task.name} size=${task.size}")
            updateTask(taskId) {
                it.copy(
                    done = 0,
                    status = TransferStatus.QUEUED,
                    detail = when (work) {
                        is Work.Upload -> "等待上传"
                        is Work.Clipboard -> "等待取回"
                        is Work.Download -> "等待下载"
                    },
                )
            }
            queue.addLast(work)
            pump()
        }
    }

    /// Hands a finished download to whatever the phone uses for that type.
    /// The file is already local, so this never touches the socket: a
    /// MediaStore row or a FileProvider URI is handed over with an explicit
    /// read grant, and a phone with no handler gets a plain sentence instead
    /// of a silent no-op.
    fun open(taskId: Long): Boolean {
        val task = _tasks.value.firstOrNull { it.id == taskId } ?: return false
        if (!task.openable) return false
        val intent = Intent(Intent.ACTION_VIEW)
            .setDataAndType(Uri.parse(task.openUri), mimeTypeOf(task.name))
            .addFlags(Intent.FLAG_GRANT_READ_URI_PERMISSION or Intent.FLAG_ACTIVITY_NEW_TASK)
        return try {
            appContext.startActivity(intent)
            true
        } catch (e: ActivityNotFoundException) {
            Log.i(TAG, "open task=$taskId no handler for ${task.name}")
            _notice.value = "手机上没有能打开「${task.name}」的应用"
            false
        } catch (e: Exception) {
            Log.w(TAG, "open task=$taskId failed: ${e.message}")
            _notice.value = "打不开「${task.name}」，文件可能已被移走"
            false
        }
    }

    fun clearFinished() {
        synchronized(lock) {
            val kept = _tasks.value.filter { it.active }.map { it.id }.toSet()
            _tasks.update { list -> list.filter { it.active } }
            retryable.keys.retainAll(kept)
        }
    }

    // ---- events from the socket ----------------------------------------------

    fun onJson(message: JSONObject) {
        if (message.optString("type") != "file") return
        // A refusal can carry a code (`channel_off`, `forbidden_path`, ...).
        // Showing it is the difference between "the host said no" and knowing
        // what to change, so a coded refusal is routed before the action
        // dispatch, which mostly only knows the old `action`-only shape.
        val refusal = if (!message.optBoolean("ok", true)) FileErrors.from(message) else null
        if (refusal != null && message.optString("action") != "listing") {
            onRefused(message.optString("action"), refusal.first, refusal.second)
            return
        }
        when (message.optString("action")) {
            "listing" -> onListing(message)
            "sending" -> onSending(message)
            "accept" -> onAccept(message)
            "file-ack", "file-nack" -> onAck(message)
            "done" -> onDone(message)
            "eof" -> onEof(message)
            "cancelled" -> onHostCancel(message)
            "cancel" -> onHostCancel(message)
            "file-failed" -> onHostCancel(message)
            "mkdir" -> onMkdir(message)
            "clipboard" -> onClipboardSet(message)
            "forbidden_path" -> {
                _notice.value = "主机不允许写入该位置。"
                failIfActive(message)
            }
            else -> Unit
        }
    }

    /// One refusal from the host. The panel shows the code under the list for
    /// a browse; a refusal aimed at the running transfer fails its row with
    /// the same sentence, so the code is visible where the download was
    /// started.
    private fun onRefused(action: String, code: String, message: String) {
        val text = FileErrors.describe(code, message)
        Log.w(TAG, "file refused action=$action code=$code")
        when (action) {
            "listing" -> _notice.value = "无法打开该文件夹：$text"
            "mkdir" -> {
                synchronized(lock) { pendingFolder = null }
                _notice.value = "无法创建文件夹：$text"
            }
            "forbidden_path" ->
                if (active != null) failActive(text) else _notice.value = text
            "sending", "request", "pull", "eof", "complete", "offer", "cancel" ->
                if (active != null) failActive(text) else _notice.value = text
            else -> _notice.value = text
        }
    }

    /// A socket-level `error` whose code is about files (a session that never
    /// declared the `files` channel gets `channel_off` this way for packets
    /// without a `file` envelope). Kept inside the panel rather than letting
    /// the connection treat it as a dead link.
    fun onSessionError(code: String, message: String) {
        val text = FileErrors.describe(code, message)
        Log.w(TAG, "file session error code=$code")
        if (active != null) failActive(text) else _notice.value = text
    }

    /// True while a transfer is waiting or running. The connection uses it to
    /// attribute a coded file error to the panel.
    fun isTransferring(): Boolean = synchronized(lock) { active != null || queue.isNotEmpty() }

    fun onChunk(id: Int, offset: Long, data: ByteArray) {
        if (id != activeHostId) return
        chunkQueue.trySend(IncomingChunk(offset, data))
    }

    /// The answer to `createFolder`. A success carries the normalized `path`,
    /// a refusal carries `message`; either way the folder is re-listed so the
    /// panel shows what really exists instead of what was typed.
    private fun onMkdir(message: JSONObject) {
        val pending = synchronized(lock) {
            val current = pendingFolder
            pendingFolder = null
            current
        } ?: return
        if (message.optBoolean("ok", false)) {
            Log.i(
                TAG,
                "mkdir ok name=${pending.name} path=${message.optString("path")}",
            )
            _notice.value = "已创建文件夹「${pending.name}」"
        } else {
            val why = NewFolder.failureText(message.optString("message"))
            Log.w(TAG, "mkdir failed name=${pending.name} why=$why")
            _notice.value = "无法创建文件夹：$why"
        }
        browse(pending.dest)
    }

    /// One `0x18` answer to the clipboard pull. Only the running pull cares;
    /// replies that arrive while an ordinary download runs are dropped.
    fun onClipboardChunk(id: Int, status: Int, offset: Long, data: ByteArray) {
        if (active !is Work.Clipboard) return
        clipboardReplies.trySend(ClipboardReply(id, status, offset, data))
    }

    /// The socket is gone. Nothing in flight can finish: the host forgot these
    /// transfer ids with the session. Partial files are removed so the next
    /// attempt does not resume into bytes nobody verified.
    fun onDisconnected() {
        synchronized(lock) {
            pendingFolder = null
            if (clipboardPick != null) {
                clipboardPick = null
                _clipboardSend.value = ClipboardSendState(
                    message = "连接已断开，文件没能放进主机剪贴板。",
                    failed = true,
                )
            }
            dropActive()
            while (queue.isNotEmpty()) {
                val work = queue.removeFirst()
                finishTask(work.localId, TransferStatus.FAILED, "连接已断开，未开始")
            }
            if (_tasks.value.any { it.active }) {
                _tasks.update { list ->
                    list.map {
                        if (it.active) {
                            it.copy(status = TransferStatus.FAILED, detail = "连接已断开")
                        } else {
                            it
                        }
                    }
                }
            }
        }
    }

    // ---- download ------------------------------------------------------------

    private fun onSending(message: JSONObject) {
        val work = active as? Work.Download ?: return
        val hostId = message.optInt("id")
        if (hostId <= 0) {
            failActive(
                FileErrors.describe(
                    message.optString("code"),
                    message.optString("message", "主机拒绝了这次下载"),
                ),
            )
            return
        }
        activeHostId = hostId
        // The host's `sending` name can be empty (its transfer struct is moved
        // before the JSON is built); the name the user picked is the truth.
        val name = message.optString("name").ifBlank { work.name }
        val size = message.optLong("size", work.size)
        scope.launch {
            val sink = openSink(work.localId, name, size)
            if (sink == null) {
                failActive("无法在 Download 中创建文件")
                return@launch
            }
            synchronized(lock) {
                downloadSink = sink
                updateTask(work.localId) {
                    it.copy(name = sink.name, size = size, status = TransferStatus.RUNNING, detail = "下载中")
                }
                if (!sendJson(
                        JSONObject().put("type", "file")
                            .put("action", "pull").put("id", hostId).put("offset", 0L),
                    )
                ) {
                    failActive("连接已断开")
                }
            }
        }
    }

    private fun writeChunk(chunk: IncomingChunk) {
        val sink = downloadSink ?: return
        if (chunk.offset != sink.received) {
            // Not the contiguous point the host should be at. Ask it to resend
            // from what we actually have instead of writing a hole.
            Log.w(TAG, "chunk offset ${chunk.offset} != ${sink.received}, re-pulling")
            sendJson(
                JSONObject().put("type", "file")
                    .put("action", "pull").put("id", activeHostId).put("offset", sink.received),
            )
            return
        }
        sink.stream.write(chunk.data)
        sink.stream.flush()
        sink.received += chunk.data.size
        updateTask(sink.localId) { it.copy(done = sink.received) }
        if (sink.received >= sink.size) {
            completeDownload(sink)
        } else {
            sendJson(
                JSONObject().put("type", "file")
                    .put("action", "pull").put("id", activeHostId).put("offset", sink.received),
            )
        }
    }

    private fun onEof(message: JSONObject) {
        val id = message.optInt("id")
        val sink = downloadSink ?: return
        if (id != activeHostId) return
        if (!message.optBoolean("ok", true)) {
            failActive(
                FileErrors.describe(
                    message.optString("code"),
                    message.optString("message", "主机在发送文件时出错"),
                ),
            )
            return
        }
        sink.eofSeen = true
        if (sink.received >= sink.size) {
            completeDownload(sink)
            return
        }
        // The control channel is drained before file bytes, so the final chunk
        // can arrive after `eof`; give it a short grace window.
        scope.launch {
            delay(EOF_GRACE_MS)
            val current = downloadSink
            if (current === sink && current.received < current.size) {
                failActive("传输不完整（${current.received}/${current.size} 字节）")
            }
        }
    }

    // ---- clipboard files -----------------------------------------------------

    /// Pulls one host clipboard file range by range. The host answers one
    /// `0x18` packet per request, so the loop is strictly one request in
    /// flight: a queue of requests would only make a refused copy harder to
    /// place. A refusal deletes the partial row, exactly like a failed
    /// download, so the phone never keeps a half file.
    private fun startClipboardPull(work: Work.Clipboard) {
        updateTask(work.localId) {
            it.copy(status = TransferStatus.RUNNING, detail = "正在读取主机剪贴板…")
        }
        clipboardJob = scope.launch {
            // A reply a cancelled pull never consumed must not be judged
            // against this file.
            while (clipboardReplies.tryReceive().isSuccess) Unit
            val sink = openSink(work.localId, work.name, work.size)
            if (sink == null) {
                failActive("无法在 Download 中创建文件")
                return@launch
            }
            synchronized(lock) {
                downloadSink = sink
                updateTask(work.localId) {
                    it.copy(name = sink.name, status = TransferStatus.RUNNING, detail = "下载中")
                }
            }
            val pull = ClipboardPull(work.hostId, work.size)
            try {
                while (true) {
                    if (active !== work) return@launch
                    val range = pull.next() ?: break
                    val sent = sendJson(
                        JSONObject().put("type", "file")
                            .put("action", "clipboard-pull")
                            .put("id", range.id)
                            .put("offset", range.offset)
                            .put("length", range.length),
                    )
                    if (!sent) {
                        failActive("连接已断开")
                        return@launch
                    }
                    val reply = withTimeoutOrNull(CLIPBOARD_TIMEOUT_MS) {
                        clipboardReplies.receive()
                    }
                    if (reply == null) {
                        failActive("主机长时间没有返回剪贴板文件，请重试")
                        return@launch
                    }
                    when (val judged = pull.accept(
                        reply.id, reply.status, reply.offset, reply.data.size,
                    )) {
                        is ClipboardPull.Reply.Refused -> {
                            Log.i(TAG, "clipboard pull refused id=${work.hostId}: ${judged.message}")
                            failActive(judged.message)
                            return@launch
                        }
                        is ClipboardPull.Reply.Accepted -> {
                            sink.stream.write(reply.data)
                            sink.stream.flush()
                            sink.received = pull.received
                            updateTask(work.localId) { it.copy(done = pull.received) }
                            if (judged.complete) break
                        }
                    }
                }
                if (pull.received < work.size) {
                    failActive("传输不完整（${pull.received}/${work.size} 字节）")
                    return@launch
                }
                Log.i(TAG, "clipboard pull done id=${work.hostId} name=${sink.name} bytes=${pull.received}")
                completeDownload(sink)
            } catch (e: Exception) {
                Log.w(TAG, "clipboard write failed: ${e.message}")
                failActive("写入失败：${e.message ?: "存储不可用"}")
            }
        }
    }

    private fun completeDownload(sink: DownloadSink) {
        synchronized(lock) {
            if (downloadSink !== sink) return
            downloadSink = null
            var renamed = false
            try {
                sink.stream.flush()
                sink.stream.close()
                // The bytes were written next to the final name, never into
                // it: a failed transfer leaves only a `.part`, and a reader
                // opening the folder can never see a half file under the name
                // it expects.
                renamed = sink.part?.let { part ->
                    sink.file != null && (!sink.file.exists() || sink.file.delete()) &&
                        part.renameTo(sink.file)
                } ?: true
            } catch (e: Exception) {
                Log.w(TAG, "closing download failed: ${e.message}")
            }
            if (!renamed) {
                runCatching { sink.part?.delete() }
                finishTask(sink.localId, TransferStatus.FAILED, "无法保存到应用目录")
                active = null
                activeHostId = 0
                pump()
                return
            }
            val displayPath = sink.displayPath
            // The file lives in `getExternalFilesDir()`, which no viewer may
            // read by path: hand it over as a granted FileProvider URI.
            val openUri = sink.file?.let { file ->
                runCatching {
                    FileProvider.getUriForFile(
                        appContext, "${appContext.packageName}.files", file,
                    ).toString()
                }.getOrNull()
            }.orEmpty()
            finishTask(
                sink.localId, TransferStatus.DONE,
                "已保存到 $displayPath", openUri,
            )
            _notice.value = "已保存到 $displayPath"
            active = null
            activeHostId = 0
            pump()
        }
    }

    // ---- upload --------------------------------------------------------------

    private fun onAccept(message: JSONObject) {
        val work = active as? Work.Upload ?: return
        val hostId = message.optInt("id")
        if (hostId <= 0 || !message.optBoolean("ok", true)) {
            failActive("主机拒绝了这次上传")
            return
        }
        activeHostId = hostId
        uploadAcked = 0
        uploadNacked = false
        val chunk = message.optInt("chunk", 256 * 1024)
            .coerceIn(16 * 1024, 4 * 1024 * 1024)
        val startAt = message.optLong("offset", 0)
        Log.i(
            TAG,
            "upload start id=$hostId size=${work.size} chunk=$chunk start=$startAt " +
                "window=${UPLOAD_WINDOW_CHUNKS * chunk}",
        )
        updateTask(work.localId) {
            it.copy(status = TransferStatus.RUNNING, done = startAt, detail = "上传中")
        }
        uploadJob = scope.launch {
            var sent = startAt
            var input: java.io.InputStream
            // Opens the picked file positioned at @p offset. A nack asks for
            // bytes already behind the stream, so the stream is reopened
            // rather than seeking backwards (content URIs need not support
            // mark/reset).
            fun openAt(offset: Long): java.io.InputStream? {
                val stream = resolver.openInputStream(work.uri) ?: return null
                var skipped = 0L
                while (skipped < offset) {
                    val n = stream.skip(offset - skipped)
                    if (n <= 0) {
                        runCatching { stream.close() }
                        return null
                    }
                    skipped += n
                }
                return stream
            }
            input = openAt(startAt) ?: run {
                failActive("无法读取所选文件")
                return@launch
            }
            try {
                while (sent < work.size) {
                    if (active !== work) return@launch
                    // Stay within the host's ack window. Acks arrive in
                    // batched steps, so one ack may not be enough to get
                    // under the window, and a conflated token can be
                    // stale — wait until the durable point actually
                    // advances, against one overall deadline.
                    if (sent - uploadAcked > UPLOAD_WINDOW_CHUNKS * chunk) {
                        val deadline = SystemClock.elapsedRealtime() + ACK_TIMEOUT_MS
                        Log.i(
                            TAG,
                            "ack wait sent=$sent acked=$uploadAcked " +
                                "gap=${sent - uploadAcked}",
                        )
                        var waitedMs = 0L
                        while (!uploadNacked &&
                            sent - uploadAcked > UPLOAD_WINDOW_CHUNKS * chunk
                        ) {
                            val left = deadline - SystemClock.elapsedRealtime()
                            if (left <= 0) break
                            val before = SystemClock.elapsedRealtime()
                            withTimeoutOrNull(left) { uploadAck.receive() }
                            waitedMs += SystemClock.elapsedRealtime() - before
                        }
                        Log.i(
                            TAG,
                            "ack wait done waitedMs=$waitedMs sent=$sent " +
                                "acked=$uploadAcked nacked=$uploadNacked",
                        )
                        if (!uploadNacked &&
                            sent - uploadAcked > UPLOAD_WINDOW_CHUNKS * chunk
                        ) {
                            failActive("主机长时间没有确认上传，请重试")
                            return@launch
                        }
                    }
                    if (uploadNacked) {
                        // The host explicitly asked for a range at its
                        // contiguous point; resume there so the hole is
                        // filled again.
                        uploadNacked = false
                        runCatching { input.close() }
                        input = openAt(uploadAcked) ?: run {
                            failActive("无法从主机确认的位置继续读取文件")
                            return@launch
                        }
                        sent = uploadAcked
                    }
                    val want = minOf(chunk.toLong(), work.size - sent).toInt()
                    val buffer = ByteArray(want)
                    var read = 0
                    val readAt = SystemClock.elapsedRealtime()
                    while (read < want) {
                        val n = input.read(buffer, read, want - read)
                        if (n <= 0) break
                        read += n
                    }
                    val readMs = SystemClock.elapsedRealtime() - readAt
                    if (read <= 0) {
                        failActive("读取文件时提前结束")
                        return@launch
                    }
                    if (!sendFileData(hostId, sent, buffer, read)) {
                        failActive("连接已断开")
                        return@launch
                    }
                    sent += read
                    Log.d(
                        TAG,
                        "sent off=${sent - read} len=$read sent=$sent " +
                            "acked=$uploadAcked readMs=$readMs",
                    )
                    updateTask(work.localId) { it.copy(done = sent) }
                }
                sendJson(
                    JSONObject().put("type", "file")
                        .put("action", "complete").put("id", hostId),
                )
            } catch (e: Exception) {
                failActive("上传失败：${e.message ?: "读取文件出错"}")
            } finally {
                runCatching { input.close() }
            }
        }
    }

    private fun onAck(message: JSONObject) {
        if (active !is Work.Upload) return
        if (message.optInt("id") != activeHostId) return
        val received = message.optLong("received", -1)
        if (received < 0) return
        val previous = uploadAcked
        uploadAcked = received
        if (message.optString("action") == "file-nack") uploadNacked = true
        uploadAck.trySend(Unit)
        Log.i(
            TAG,
            "ack received=$received step=${received - previous} " +
                "action=${message.optString("action")} nacked=$uploadNacked",
        )
        val taskId = active?.localId ?: return
        updateTask(taskId) { it.copy(done = received) }
    }

    // ---- completion bookkeeping ---------------------------------------------

    private fun onDone(message: JSONObject) {
        val work = active ?: return
        if (message.optInt("id") != activeHostId) return
        val path = message.optString("path")
        finishTask(
            work.localId, TransferStatus.DONE,
            if (path.isNotBlank()) "已保存到主机：$path" else "已完成",
        )
        val forClipboard = inClipboardPick(work.localId)
        if (!forClipboard) {
            _notice.value = if (path.isNotBlank()) "主机已保存：$path" else "上传完成"
        }
        settleClipboard(work.localId, path)
        val shown = _listing.value?.path
        synchronized(lock) {
            active = null
            activeHostId = 0
            pump()
            // The folder on screen just gained a file. Reload it so the row
            // shows up without the user reaching for 刷新; a batch that still
            // has rows queued waits until the last one lands.
            if (active == null && queue.isEmpty() &&
                work is Work.Upload && work.dest.isNotBlank() && work.dest == shown
            ) {
                browse(work.dest)
            }
        }
    }

    /// True while @p id belongs to the upload pick headed for the clipboard.
    private fun inClipboardPick(id: Long): Boolean =
        synchronized(lock) { clipboardPick?.owns(id) == true }

    /// Records one upload of the clipboard pick. When the last file settles the
    /// host paths go out as one `clipboard-set`: a partial set would paste an
    /// incomplete copy and still look successful, so nothing is sent until every
    /// file is accounted for (failed and cancelled files included).
    private fun settleClipboard(id: Long, hostPath: String?) {
        val settled = synchronized(lock) {
            val current = clipboardPick ?: return
            when (val outcome = current.settle(id, hostPath)) {
                ClipboardBatch.Outcome.IGNORED -> return
                ClipboardBatch.Outcome.WAITING -> {
                    _clipboardSend.value = _clipboardSend.value.copy(
                        settled = current.settled,
                        total = current.total,
                    )
                    return
                }
                else -> {
                    clipboardPick = null
                    Triple(current, current.paths, outcome)
                }
            }
        }
        val batch = settled.first
        val paths = settled.second
        if (settled.third != ClipboardBatch.Outcome.READY || paths.isEmpty()) {
            Log.i(TAG, "clipboard send ended without a host path total=${batch.total}")
            _clipboardSend.value = ClipboardSendState(
                total = batch.total,
                settled = batch.total,
                message = "文件没有传到主机，没能放进主机剪贴板。",
                failed = true,
            )
            return
        }
        val array = JSONArray()
        paths.forEach { array.put(it) }
        val sent = sendJson(
            JSONObject().put("type", "file")
                .put("action", "clipboard-set").put("paths", array),
        )
        Log.i(TAG, "clipboard set files=${paths.size} sent=$sent")
        _clipboardSend.value = ClipboardSendState(
            running = sent,
            total = batch.total,
            settled = batch.total,
            message = if (sent) "正在放入主机剪贴板…" else "连接已断开，文件没能放进主机剪贴板。",
            failed = !sent,
        )
    }

    /// The answer to `clipboard-set`: `ok` plus how many files the host put on
    /// its clipboard, or a `message` when it has no file clipboard (a core
    /// built without one, or a session with no desktop).
    private fun onClipboardSet(message: JSONObject) {
        if (!_clipboardSend.value.running) return
        val ok = message.optBoolean("ok", false)
        val count = message.optInt("count", 0)
        val raw = message.optString("message")
        Log.i(TAG, "clipboard set answer ok=$ok count=$count message=$raw")
        _clipboardSend.value = _clipboardSend.value.copy(
            running = false,
            message = if (ok) "已把 $count 个文件放进主机剪贴板，可在远程桌面粘贴。" else ClipboardBatch.failureText(raw),
            failed = !ok,
        )
        if (ok) _notice.value = "已放入主机剪贴板：$count 个文件"
    }

    private fun onHostCancel(message: JSONObject) {
        val work = active ?: return
        val id = message.optInt("id")
        if (id != 0 && id != activeHostId) return
        val why = FileErrors.describe(
            message.optString("code"),
            message.optString("message").ifBlank { "主机取消了传输" },
        )
        failActive(why)
    }

    private fun failIfActive(message: JSONObject) {
        if (active != null) onHostCancel(message)
    }

    private fun failActive(reason: String) {
        val work = active ?: return
        synchronized(lock) {
            dropActive()
            finishTask(work.localId, TransferStatus.FAILED, reason)
            settleClipboard(work.localId, null)
            pump()
        }
    }

    /// Closes and removes the in-flight transfer's resources. The caller owns
    /// the task status.
    private fun dropActive() {
        uploadJob?.cancel()
        uploadJob = null
        clipboardJob?.cancel()
        clipboardJob = null
        val sink = downloadSink
        downloadSink = null
        if (sink != null) {
            runCatching { sink.stream.close() }
            // A cancelled or failed download leaves nothing behind: the final
            // name never existed (the stream wrote `<name>.part`).
            runCatching { sink.part?.delete() }
        }
        active = null
        activeHostId = 0
        uploadAcked = 0
        uploadNacked = false
    }

    private fun enqueue(work: Work) {
        synchronized(lock) {
            _tasks.update { list ->
                list + TransferTask(
                    id = work.localId,
                    kind = if (work is Work.Upload) TransferKind.UPLOAD else TransferKind.DOWNLOAD,
                    name = when (work) {
                        is Work.Download -> work.name
                        is Work.Upload -> work.name
                        is Work.Clipboard -> work.name
                    },
                    size = when (work) {
                        is Work.Download -> work.size
                        is Work.Upload -> work.size
                        is Work.Clipboard -> work.size
                    },
                    done = 0,
                    status = TransferStatus.QUEUED,
                    detail = when (work) {
                        is Work.Upload -> "等待上传"
                        is Work.Clipboard -> "等待取回"
                        is Work.Download -> "等待下载"
                    },
                    sourceId = (work as? Work.Clipboard)?.hostId ?: 0,
                )
            }
            retryable[work.localId] = work
            queue.addLast(work)
            pump()
        }
    }

    /// Starts the next queued item. Called with `lock` held (or from the one
    /// writer path), and every caller re-checks `active`.
    private fun pump() {
        synchronized(lock) {
            if (active != null || queue.isEmpty()) return
            val work = queue.removeFirst()
            active = work
            activeHostId = 0
            when (work) {
                is Work.Download -> {
                    updateTask(work.localId) {
                        it.copy(status = TransferStatus.RUNNING, detail = "正在请求主机文件…")
                    }
                    if (!sendJson(
                            JSONObject().put("type", "file")
                                .put("action", "request").put("path", work.remotePath),
                        )
                    ) {
                        failActive("连接已断开")
                    }
                }
                is Work.Clipboard -> startClipboardPull(work)
                is Work.Upload -> {
                    updateTask(work.localId) {
                        it.copy(status = TransferStatus.RUNNING, detail = "正在等待主机接收…")
                    }
                    // An explicit `dest` overrides the host's per-day folder,
                    // so the file lands in the folder the panel is showing.
                    if (!sendJson(
                            JSONObject().put("type", "file")
                                .put("action", "offer")
                                .put("name", work.name)
                                .put("size", work.size)
                                .put("dest", work.dest)
                                .put("offset", 0)
                                .put("resume", work.resume),
                        )
                    ) {
                        failActive("连接已断开")
                    }
                }
            }
        }
    }

    // ---- listing -------------------------------------------------------------

    private fun onListing(message: JSONObject) {
        val attemptedRestore = restoring
        restoring = ""
        // A browse attempted while the link was down left the "connection is
        // gone" line behind; a listing that arrived proves it is back, so the
        // panel must not keep saying the opposite.
        if (message.optBoolean("ok", true) && _notice.value == NOTICE_NO_LINK) {
            _notice.value = ""
        }
        if (!message.optBoolean("ok", true)) {
            // The remembered folder may have been renamed or deleted on the
            // host since the last visit. Falling back to the volume list is
            // the only answer that leaves a usable page behind.
            if (BrowseMemory.staleRestore(attemptedRestore, browseHistory.remembered(address))) {
                browseHistory.forget(address)
                Log.i(TAG, "browse restore stale address=$address path=$attemptedRestore")
                staleNotice = true
                _notice.value = NOTICE_STALE_BROWSE
                // Straight to the wire: the public `browse` would clear the
                // sentence the fallback just set.
                requestBrowse("")
                return
            }
            val text = FileErrors.describe(
                message.optString("code"),
                message.optString("message", "主机拒绝了请求"),
            )
            _notice.value = "无法打开该文件夹：$text"
            return
        }
        val path = message.optString("path")
        // Every listing that paints becomes the place the next open lands.
        // An empty path is the volume list, which is also worth remembering:
        // a user who went back to the roots should not be dropped deep again.
        browseHistory.remember(address, path)
        val entries = mutableListOf<RemoteEntry>()
        val array = message.optJSONArray("entries") ?: JSONArray()
        for (i in 0 until array.length()) {
            val item = array.optJSONObject(i) ?: continue
            entries.add(
                RemoteEntry(
                    name = item.optString("name"),
                    dir = item.optBoolean("dir"),
                    size = item.optLong("size"),
                    path = item.optString("path"),
                ),
            )
        }
        _listing.value = RemoteListing(
            path = path,
            parent = message.optString("parent"),
            home = message.optString("root"),
            entries = entries,
        )
    }

    // ---- storage -------------------------------------------------------------

    private class DownloadSink(
        val localId: Long,
        val name: String,
        val size: Long,
        val stream: OutputStream,
        val displayPath: String,
        /// The file the finished download is renamed to.
        val file: File?,
        /// The in-progress file the stream writes into (`<name>.part` next to
        /// [file]); it is renamed on completion and deleted on failure.
        val part: File?,
    ) {
        var received = 0L
        var eofSeen = false
    }

    private class IncomingChunk(val offset: Long, val data: ByteArray)

    private class ClipboardReply(
        val id: Int,
        val status: Int,
        val offset: Long,
        val data: ByteArray,
    )

    /// Creates the destination file under `getExternalFilesDir()/Download/moLink`.
    ///
    /// The file lives in the app's own external directory: writing needs no
    /// runtime permission on any supported release, and the panel can address
    /// it by path (`external-files-path` in `file_paths.xml`) for 打开. The
    /// stream writes into `<name>.part`; only a completed transfer is renamed
    /// to `<name>`, so a killed process leaves a `.part` that
    /// [LeftoverDownloads.sweepAppFolder] removes at the next cold start.
    private fun openSink(localId: Long, rawName: String, size: Long): DownloadSink? {
        val name = safeFileName(rawName)
        return try {
            val base = appContext.getExternalFilesDir(Environment.DIRECTORY_DOWNLOADS)
                ?: return null
            val dir = File(base, "moLink").apply { mkdirs() }
            val file = uniqueFile(dir, name)
            val part = File(dir, "${file.name}.part")
            DownloadSink(
                localId, name, size, FileOutputStream(part), file.absolutePath,
                file, part,
            )
        } catch (e: Exception) {
            Log.w(TAG, "open sink failed: ${e.message}")
            null
        }
    }


    private fun uniqueFile(dir: File, name: String): File {
        var candidate = File(dir, name)
        if (!candidate.exists()) return candidate
        val dot = name.lastIndexOf('.')
        val stem = if (dot > 0) name.substring(0, dot) else name
        val ext = if (dot > 0) name.substring(dot) else ""
        for (i in 1..99) {
            candidate = File(dir, "$stem ($i)$ext")
            if (!candidate.exists()) return candidate
        }
        return File(dir, "$stem-${System.currentTimeMillis()}$ext")
    }

    private fun readMeta(uri: Uri): Pair<String, Long>? {
        var name = "file"
        var size = -1L
        runCatching {
            resolver.query(uri, null, null, null, null)?.use { cursor ->
                if (cursor.moveToFirst()) {
                    val nameIndex = cursor.getColumnIndex(OpenableColumns.DISPLAY_NAME)
                    if (nameIndex >= 0) name = cursor.getString(nameIndex) ?: name
                    val sizeIndex = cursor.getColumnIndex(OpenableColumns.SIZE)
                    if (sizeIndex >= 0) size = cursor.getLong(sizeIndex)
                }
            }
        }
        if (size < 0) {
            size = runCatching {
                resolver.openAssetFileDescriptor(uri, "r")?.use { it.length }
            }.getOrNull() ?: -1L
        }
        if (size < 0) return null
        return safeFileName(name) to size
    }

    private fun sendFileData(hostId: Int, offset: Long, data: ByteArray, length: Int): Boolean {
        val payloadLength = 16 + length
        val packet = ByteBuffer.allocate(Molk.PACKET_HEADER_BYTES + payloadLength)
            .order(ByteOrder.LITTLE_ENDIAN)
        packet.put('M'.code.toByte()).put('O'.code.toByte())
            .put('L'.code.toByte()).put('K'.code.toByte())
        packet.put(Molk.PROTOCOL_VERSION.toByte())
        packet.put(Molk.TYPE_FILE_DATA.toByte())
        packet.putShort(0)
        packet.putInt(0)
        packet.putInt(0)
        packet.putLong(0)
        packet.putInt(payloadLength)
        packet.putInt(0)
        packet.putInt(hostId)
        packet.putInt(0)
        packet.putLong(offset)
        packet.put(data, 0, length)
        return sendBinary(packet.array())
    }

    // ---- helpers -------------------------------------------------------------

    private fun updateTask(id: Long, block: (TransferTask) -> TransferTask) {
        val now = SystemClock.elapsedRealtime()
        _tasks.update { list ->
            list.map { current ->
                if (current.id != id) {
                    current
                } else {
                    val next = block(current)
                    if (next.status != TransferStatus.RUNNING) {
                        // A finished row keeps no speed: it shows its result,
                        // and a stale "1.2 MB/s" beside 「已取消」 reads wrong.
                        next.copy(rateBps = 0, sample = null)
                    } else {
                        // Every progress tick is one reading for the rate; the
                        // first one only starts the clock.
                        val reading = TransferRate.Sample(now, next.done)
                        val previous = current.sample
                        val speed = if (previous == null) {
                            0L
                        } else {
                            TransferRate.smoothed(
                                current.rateBps,
                                TransferRate.bytesPerSecond(previous, reading),
                            )
                        }
                        next.copy(rateBps = speed, sample = reading)
                    }
                }
            }
        }
    }

    private fun finishTask(
        id: Long,
        status: TransferStatus,
        detail: String,
        openUri: String = "",
    ) {
        updateTask(id) { it.copy(status = status, detail = detail, openUri = openUri) }
        // A finished task needs no request any more; a failed one keeps it so
        // the row can offer 重试. Completion runs on the writer coroutine,
        // which does not hold `lock`, so touch the map under it.
        if (status == TransferStatus.DONE) {
            synchronized(lock) { retryable.remove(id) }
        }
    }

    private fun safeFileName(raw: String): String {
        val base = raw.substringAfterLast('/').substringAfterLast('\\')
        val cleaned = base
            .replace(Regex("[\\u0000-\\u001f/:*?\"<>|]"), "_")
            .trim()
        return cleaned.ifBlank { "file" }
    }

    private fun mimeTypeOf(name: String): String {
        val ext = name.substringAfterLast('.', "").lowercase()
        return android.webkit.MimeTypeMap.getSingleton()
            .getMimeTypeFromExtension(ext) ?: "application/octet-stream"
    }

    /// Host paths use the host's separator. A root row carries its own
    /// absolute path; everything else is joined onto the displayed folder.
    private fun joinPath(base: String, name: String): String {
        if (base.isEmpty()) return name
        val separator = if (base.contains('\\')) "\\" else "/"
        val trimmed = base.trimEnd('/', '\\')
        return if (trimmed.isEmpty()) separator + name else "$trimmed$separator$name"
    }

    private companion object {
        const val TAG = "MolinkFiles"
        const val NOTICE_NO_LINK = "连接已断开，无法读取主机文件。"
        const val NOTICE_STALE_BROWSE = "上次浏览的文件夹已不存在，已回到「磁盘与文件夹」。"
        const val UPLOAD_WINDOW_CHUNKS = 4L
        const val ACK_TIMEOUT_MS = 8_000L
        const val EOF_GRACE_MS = 1_500L
        /// One clipboard-pull range: the host re-reads its clipboard and the
        /// reply is capped at 256 KiB, so this is a per-range budget.
        const val CLIPBOARD_TIMEOUT_MS = 10_000L
        /// A `mkdir` answer is one small JSON line; several seconds is already
        /// a host that is not going to answer.
        const val MKDIR_TIMEOUT_MS = 6_000L
    }
}
