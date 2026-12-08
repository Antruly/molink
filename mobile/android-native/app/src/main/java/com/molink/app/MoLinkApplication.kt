package com.molink.app

import android.app.Application
import android.app.NotificationChannel
import android.app.NotificationManager
import android.app.PendingIntent
import android.content.Context
import android.content.Intent
import android.os.Build
import androidx.core.app.NotificationCompat
import com.molink.app.notify.NoticeRow
import com.molink.app.notify.noticeId
import com.molink.app.notify.retryId
import com.molink.app.notify.stopId
import kotlinx.coroutines.flow.MutableStateFlow
import kotlinx.coroutines.flow.StateFlow
import kotlinx.coroutines.flow.asStateFlow

/// The process-level owner of the live sessions. The sockets live here rather
/// than in the activity, so leaving the app (home, recents, task swipe) keeps
/// them connected: the UI only binds to this registry. The foreground service
/// (see SessionKeepAliveService) keeps the process alive while it has sessions.
class MoLinkApplication : Application() {

    /// Created on first use; the UI takes the same instance on every activity
    /// recreation, so a rotation or a return to the app never reconnects.
    internal val registry: SessionRegistry by lazy { SessionRegistry(this) }

    /// Set when the user taps a per-session notification: the session page must
    /// open that host. The activity reads the intent itself and hands the
    /// address over here, so a tap that arrives while the app is already on top
    /// (onNewIntent) behaves exactly like a cold start.
    private val _openRequest = MutableStateFlow<String?>(null)
    val openRequest: StateFlow<String?> = _openRequest.asStateFlow()

    /// Set together with [openRequest] when the tap came from a transfer
    /// result: the session page then opens on its file browser instead of the
    /// picture, because the row the user tapped was about a file.
    private val _openFilesRequest = MutableStateFlow<String?>(null)
    val openFilesRequest: StateFlow<String?> = _openFilesRequest.asStateFlow()

    /// The session whose file browser is on screen right now, or null. A
    /// transfer that ends while its own browser is open is already visible as
    /// a row, so no shade notification is posted for it.
    @Volatile
    var openFilesAddress: String? = null

    override fun onCreate() {
        super.onCreate()
        SessionKeepAlive.ensureChannels(this)
        cleanLeftovers()
    }

    /// A download whose process was killed mid-flight leaves a pending
    /// MediaStore row and its `.pending-…` file, which no file manager lists and
    /// no queue row owns. Remove them once per process, off the main thread: a
    /// query plus a few deletes must not delay the first frame, and nothing can
    /// be transferring yet.
    private fun cleanLeftovers() {
        val app = this
        Thread({
            val rows = com.molink.app.transfer.LeftoverDownloads.cleanNow(app.contentResolver)
            // Downloads stream into `<name>.part` under the app's own external
            // Download folder and are renamed only when complete; a process
            // killed mid-transfer leaves the part behind.
            val folder = java.io.File(
                app.getExternalFilesDir(android.os.Environment.DIRECTORY_DOWNLOADS),
                "moLink",
            )
            val parts = com.molink.app.transfer.LeftoverDownloads.sweepAppFolder(folder)
            val removed = rows + parts
            if (removed.isNotEmpty()) {
                android.util.Log.i(
                    "MolinkFiles",
                    "cold start: " + com.molink.app.transfer.LeftoverDownloads.report(removed),
                )
            }
        }, "molink-cold-start").start()
    }

    fun requestOpen(address: String, files: Boolean = false) {
        _openRequest.value = address
        if (files) _openFilesRequest.value = address
    }

    fun consumeOpen() {
        _openRequest.value = null
    }

    fun consumeOpenFiles() {
        _openFilesRequest.value = null
    }
}

/// The shade row for a finished transfer. One row per session, posted only
/// while that session's file browser is not on screen: the panel already
/// shows the same outcome as a task row, and a second copy in the shade is
/// noise. Tapping it lands on the session page with the file browser open.
internal object TransferNotices {
    const val CHANNEL_ID = "molink_transfers"

    fun post(
        context: Context,
        address: String,
        label: String,
        text: com.molink.app.notify.TransferNoticeText,
        failed: Boolean,
    ) {
        val manager = context.getSystemService(NotificationManager::class.java) ?: return
        val id = com.molink.app.notify.transferNoticeId(address)
        val open = PendingIntent.getService(
            context,
            id,
            Intent(context, SessionKeepAliveService::class.java)
                .setAction(SessionKeepAliveService.ACTION_OPEN)
                .putExtra(SessionKeepAliveService.EXTRA_ADDRESS, address)
                .putExtra(SessionKeepAliveService.EXTRA_FILES, true),
            PendingIntent.FLAG_IMMUTABLE or PendingIntent.FLAG_UPDATE_CURRENT,
        )
        val builder = NotificationCompat.Builder(context, CHANNEL_ID)
            .setSmallIcon(R.drawable.ic_stat_molink)
            .setContentTitle(text.title)
            .setContentText(text.text)
            // The host name is the sub-text, the same rule as the session rows:
            // an unnamed host would otherwise repeat its address.
            .apply { if (label.isNotBlank() && label != address) setSubText(label) }
            .setContentIntent(open)
            // A finished transfer is not ongoing: a tap opens and the row goes.
            .setAutoCancel(true)
            .setOnlyAlertOnce(true)
            .setSilent(!failed)
            .setCategory(NotificationCompat.CATEGORY_STATUS)
            .setPriority(if (failed) NotificationCompat.PRIORITY_DEFAULT else NotificationCompat.PRIORITY_LOW)
        if (text.text.length > 40) {
            builder.setStyle(NotificationCompat.BigTextStyle().bigText(text.text))
        }
        // Same id as the running row: this call replaces the progress bar with
        // the result (the bar goes with the notification it belonged to), and
        // its auto-cancel and non-ongoing flags win.
        manager.notify(id, builder.build())
    }

    /// The row that stays up while the queue is moving. Same id as [post], so
    /// the running bar is replaced -- not stacked under -- by the result row
    /// when the batch ends. Silent and non-alerting: a download must not buzz
    /// the phone every percent.
    fun postProgress(
        context: Context,
        address: String,
        label: String,
        line: com.molink.app.transfer.TransferProgressLine,
    ) {
        val manager = context.getSystemService(NotificationManager::class.java) ?: return
        val id = com.molink.app.notify.transferNoticeId(address)
        val open = PendingIntent.getService(
            context,
            id,
            Intent(context, SessionKeepAliveService::class.java)
                .setAction(SessionKeepAliveService.ACTION_OPEN)
                .putExtra(SessionKeepAliveService.EXTRA_ADDRESS, address)
                .putExtra(SessionKeepAliveService.EXTRA_FILES, true),
            PendingIntent.FLAG_IMMUTABLE or PendingIntent.FLAG_UPDATE_CURRENT,
        )
        val cancel = PendingIntent.getService(
            context,
            com.molink.app.notify.transferCancelId(address),
            Intent(context, SessionKeepAliveService::class.java)
                .setAction(SessionKeepAliveService.ACTION_CANCEL_TRANSFERS)
                .putExtra(SessionKeepAliveService.EXTRA_ADDRESS, address),
            PendingIntent.FLAG_IMMUTABLE or PendingIntent.FLAG_UPDATE_CURRENT,
        )
        val builder = NotificationCompat.Builder(context, CHANNEL_ID)
            .setSmallIcon(R.drawable.ic_stat_molink)
            .setContentTitle(line.title)
            .setContentText(line.text)
            .apply { if (label.isNotBlank() && label != address) setSubText(label) }
            .setContentIntent(open)
            .setOngoing(true)
            .setAutoCancel(false)
            .setOnlyAlertOnce(true)
            .setSilent(true)
            .setShowWhen(false)
            .setCategory(NotificationCompat.CATEGORY_PROGRESS)
            .setPriority(NotificationCompat.PRIORITY_LOW)
            .addAction(0, context.getString(R.string.transfer_cancel), cancel)
        if (line.indeterminate) {
            builder.setProgress(0, 0, true)
        } else {
            builder.setProgress(100, line.percent, false)
        }
        manager.notify(id, builder.build())
    }

    /// The queue stopped moving (finished, cancelled, or the session went
    /// away). A result row may have just replaced it under the same id, so
    /// this is only called when there is no result to show.
    fun clearProgress(context: Context, address: String) {
        val manager = context.getSystemService(NotificationManager::class.java) ?: return
        manager.cancel(com.molink.app.notify.transferNoticeId(address))
    }
}

internal object SessionKeepAlive {
    const val CHANNEL_ID = "molink_sessions"

    /// A second channel for the notifications that are allowed to make a sound:
    /// a session that died or now wants a verification code. Keeping the
    /// keep-alive rows on a silent low channel means a session that is fine
    /// never buzzes, and a session that needs the user always does.
    const val ALERT_CHANNEL_ID = "molink_alerts"

    const val GROUP_KEY = "com.molink.app.SESSIONS"

    @Volatile
    private var running = false

    /// Ids posted by the previous publish, so a session that closed takes its
    /// row with it instead of lingering in the shade.
    private val posted = mutableSetOf<Int>()

    fun ensureChannels(context: Context) {
        if (Build.VERSION.SDK_INT < Build.VERSION_CODES.O) return
        val manager = context.getSystemService(NotificationManager::class.java) ?: return
        if (manager.getNotificationChannel(CHANNEL_ID) == null) {
            manager.createNotificationChannel(
                NotificationChannel(
                    CHANNEL_ID,
                    context.getString(R.string.keep_alive_channel),
                    NotificationManager.IMPORTANCE_LOW,
                ).apply {
                    description = context.getString(R.string.keep_alive_channel_desc)
                    setShowBadge(false)
                },
            )
        }
        if (manager.getNotificationChannel(ALERT_CHANNEL_ID) == null) {
            manager.createNotificationChannel(
                NotificationChannel(
                    ALERT_CHANNEL_ID,
                    context.getString(R.string.notice_alert_channel),
                    NotificationManager.IMPORTANCE_DEFAULT,
                ).apply {
                    description = context.getString(R.string.notice_alert_channel_desc)
                    setShowBadge(true)
                },
            )
        }
        // A transfer that ended while the user was elsewhere is worth a row but
        // not a buzz when it worked; a failure is allowed to make a sound.
        if (manager.getNotificationChannel(TransferNotices.CHANNEL_ID) == null) {
            manager.createNotificationChannel(
                NotificationChannel(
                    TransferNotices.CHANNEL_ID,
                    context.getString(R.string.transfer_channel),
                    NotificationManager.IMPORTANCE_DEFAULT,
                ).apply {
                    description = context.getString(R.string.transfer_channel_desc)
                    setShowBadge(true)
                },
            )
        }
    }

    /// Start (or refresh) the keep-alive service. The first call promotes the
    /// process to a foreground service, which is what survives the task being
    /// swiped away; later calls only update the session rows, and never need
    /// the foreground-start exemption twice.
    fun update(context: Context, rows: List<NoticeRow>) {
        if (rows.isEmpty()) {
            stop(context)
            return
        }
        ensureChannels(context)
        val attention = rows.count { it.needsAttention }
        val intent = Intent(context, SessionKeepAliveService::class.java)
            .putExtra(SessionKeepAliveService.EXTRA_COUNT, rows.size)
            .putExtra(SessionKeepAliveService.EXTRA_ATTENTION, attention)
        // With one session the foreground notification *is* that session, so
        // the shade says which host it is and why it stopped instead of only
        // "1 个会话正在进行". That also puts a failed single session on the
        // alert channel, which the silent summary could never do.
        rows.singleOrNull()?.let { row ->
            intent.putExtra(SessionKeepAliveService.EXTRA_ADDRESS, row.address)
                .putExtra(SessionKeepAliveService.EXTRA_TITLE, row.title)
                .putExtra(SessionKeepAliveService.EXTRA_STATUS, row.status)
                .putExtra(SessionKeepAliveService.EXTRA_DETAIL, row.detail)
                .putExtra(SessionKeepAliveService.EXTRA_ALERT, row.needsAttention)
                .putExtra(SessionKeepAliveService.EXTRA_RETRY, row.retryable)
        }
        if (running) {
            context.startService(intent)
        } else {
            // A background start can be refused on Android 12+; that must not
            // take the app down -- the session still lives until the process
            // is reclaimed, it just loses the foreground protection.
            try {
                androidx.core.content.ContextCompat.startForegroundService(context, intent)
                running = true
            } catch (error: Exception) {
                android.util.Log.w("MolinkKeepAlive", "foreground start refused: ${error.message}")
            }
        }
        publishRows(context, rows)
    }

    /// One row per session once there is more than one: the summary alone can
    /// say "2 个会话" but not which of them lost its picture, and tapping the
    /// summary can only open one of them. With a single session the foreground
    /// notification already is that session (see `update`), so no duplicate
    /// row is posted.
    private fun publishRows(context: Context, rows: List<NoticeRow>) {
        val manager = context.getSystemService(NotificationManager::class.java) ?: return
        val wanted = if (rows.size > 1) rows.map { noticeId(it.address) }.toSet() else emptySet()
        (posted - wanted).forEach { manager.cancel(it) }
        posted.clear()
        if (rows.size <= 1) return
        rows.forEach { row -> manager.notify(noticeId(row.address), sessionNotification(context, row)) }
        posted.addAll(wanted)
    }

    /// The notification for one session. Used both as a row under the group
    /// header and, when it is the only session, as the foreground notification
    /// itself -- one wording, so the two paths cannot drift apart.
    fun sessionNotification(context: Context, row: NoticeRow, foreground: Boolean = false): android.app.Notification {
        val id = noticeId(row.address)
        // The row opens its session through the service, not through an
        // activity intent: a notification's activity intent arrives without
        // this extra on the device tested here (the shade launched MainActivity
        // with a bare intent), while a service intent keeps the address in the
        // same process and the activity is started one hop later.
        val open = PendingIntent.getService(
            context,
            id,
            Intent(context, SessionKeepAliveService::class.java)
                .setAction(SessionKeepAliveService.ACTION_OPEN)
                .putExtra(SessionKeepAliveService.EXTRA_ADDRESS, row.address),
            PendingIntent.FLAG_IMMUTABLE or PendingIntent.FLAG_UPDATE_CURRENT,
        )
        val close = PendingIntent.getService(
            context,
            stopId(row.address),
            Intent(context, SessionKeepAliveService::class.java)
                .setAction(SessionKeepAliveService.ACTION_STOP_ONE)
                .putExtra(SessionKeepAliveService.EXTRA_ADDRESS, row.address),
            PendingIntent.FLAG_IMMUTABLE or PendingIntent.FLAG_UPDATE_CURRENT,
        )
        // 重试 sits beside 断开 only for a session that is waiting: a failure a
        // retry can fix, or a reconnect that is still backing off. Tapping it
        // restarts the socket in place, so the user does not have to open the
        // page to do the one thing the row is already asking for.
        val retry = PendingIntent.getService(
            context,
            retryId(row.address),
            Intent(context, SessionKeepAliveService::class.java)
                .setAction(SessionKeepAliveService.ACTION_RETRY)
                .putExtra(SessionKeepAliveService.EXTRA_ADDRESS, row.address),
            PendingIntent.FLAG_IMMUTABLE or PendingIntent.FLAG_UPDATE_CURRENT,
        )
        val channel = if (row.needsAttention) ALERT_CHANNEL_ID else CHANNEL_ID
        val builder = NotificationCompat.Builder(context, channel)
            .setSmallIcon(R.drawable.ic_stat_molink)
            .setContentTitle(row.title)
            .setContentText(row.status)
            // The second line is the address; when the title *is* the address
            // (a host without a name) repeating it reads as "10.0.2.2:40799 •
            // 10.0.2.2:40…" and wastes the width the reason needs.
            .apply { if (row.title != row.address) setSubText(row.address) }
            .setContentIntent(open)
            .setOngoing(true)
            .setSilent(!row.needsAttention)
            .setOnlyAlertOnce(!row.needsAttention)
            .setShowWhen(false)
            // Explicit group with our own header under it: the system groups
            // three or more notifications from one app anyway, and doing it
            // ourselves keeps the header line (count + how many need the user)
            // instead of a bare app name. Tapping a row opens that session once
            // the group is expanded, which is the standard shade gesture. A
            // single session is the header itself (foreground), so it must not
            // be filed as a child of its own group.
            .apply {
                if (!foreground) {
                    setGroup(GROUP_KEY)
                    setGroupSummary(false)
                }
            }
            .setCategory(NotificationCompat.CATEGORY_SERVICE)
            .setPriority(if (row.needsAttention) NotificationCompat.PRIORITY_DEFAULT else NotificationCompat.PRIORITY_LOW)
            .apply {
                if (row.retryable) addAction(0, context.getString(R.string.notice_retry), retry)
            }
            .addAction(0, context.getString(R.string.notice_close), close)
        // The collapsed row carries only the short line; the host-side advice
        // ("open 偏好设置 → 安全 → 允许局域网/IP 访问") is a full sentence and
        // would be cut in half there, so it goes in the expanded view.
        if (row.detail.isNotBlank() && row.detail != row.status) {
            builder.setStyle(
                NotificationCompat.BigTextStyle().bigText("${row.status}\n${row.detail}"),
            )
        }
        return builder.build()
    }

    fun stop(context: Context) {
        context.stopService(Intent(context, SessionKeepAliveService::class.java))
        running = false
        val manager = context.getSystemService(NotificationManager::class.java)
        posted.forEach { manager?.cancel(it) }
        posted.clear()
    }

    fun onServiceDestroyed() {
        running = false
    }

    /// The summary line, built here so the service and the unit tests agree on
    /// the wording.
    fun summaryFor(context: Context, count: Int, attention: Int): String = when {
        attention > 0 -> context.getString(R.string.keep_alive_attention, count, attention)
        count == 1 -> context.getString(R.string.keep_alive_one)
        else -> context.getString(R.string.keep_alive_many, count)
    }
}
