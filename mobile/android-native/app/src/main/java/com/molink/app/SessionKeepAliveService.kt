package com.molink.app

import android.app.Notification
import android.app.PendingIntent
import android.app.Service
import android.content.Intent
import android.content.pm.ServiceInfo
import android.os.Build
import android.os.Handler
import android.os.IBinder
import android.os.Looper
import androidx.core.app.NotificationCompat
import com.molink.app.notify.NoticeRow

/// Keeps the process (and therefore every open session socket) alive after the
/// user leaves the app. The sessions themselves live in the Application; this
/// service only promotes the process to a foreground one and posts the group
/// header of the session notifications (every live session has its own row,
/// posted by SessionKeepAlive), each with a way back in and a hang-up action.
class SessionKeepAliveService : Service() {

    override fun onStartCommand(intent: Intent?, flags: Int, startId: Int): Int {
        if (intent?.action == ACTION_STOP_ALL) {
            Handler(Looper.getMainLooper()).post {
                // "全部断开" in the notification is an explicit hang-up: do not
                // bring the session back on the next cold start.
                com.molink.app.store.LastSessionStore(this).clear()
                (application as? MoLinkApplication)?.registry?.closeAll()
            }
            return START_NOT_STICKY
        }
        if (intent?.action == ACTION_STOP_ONE) {
            val address = intent.getStringExtra(EXTRA_ADDRESS)
            Handler(Looper.getMainLooper()).post {
                // Only the row the user tapped goes away; the other sessions
                // keep their sockets and their pictures.
                if (!address.isNullOrBlank()) {
                    (application as? MoLinkApplication)?.registry?.close(address)
                }
            }
            return START_NOT_STICKY
        }
        if (intent?.action == ACTION_RETRY) {
            val address = intent.getStringExtra(EXTRA_ADDRESS)
            Handler(Looper.getMainLooper()).post {
                // A retry only restarts a session that is waiting; the registry
                // ignores it for one that is already connected or dialing, so a
                // stale row cannot open a second socket.
                if (!address.isNullOrBlank()) {
                    (application as? MoLinkApplication)?.registry?.retry(address)
                }
            }
            return START_NOT_STICKY
        }
        if (intent?.action == ACTION_CANCEL_TRANSFERS) {
            val address = intent.getStringExtra(EXTRA_ADDRESS)
            Handler(Looper.getMainLooper()).post {
                // 取消传输 on the progress row stops the queue of that one
                // session; every other session keeps its sockets and files.
                if (!address.isNullOrBlank()) {
                    (application as? MoLinkApplication)?.registry?.cancelTransfers(address)
                }
            }
            return START_NOT_STICKY
        }
        if (intent?.action == ACTION_OPEN) {
            val address = intent.getStringExtra(EXTRA_ADDRESS)
            val app = application as? MoLinkApplication
            if (!address.isNullOrBlank() && app != null) {
                // Set the request first: a cold start reads it while composing
                // and lands on the session page directly. A transfer row also
                // asks for the file browser, since the tap was about a file.
                app.requestOpen(address, files = intent.getBooleanExtra(EXTRA_FILES, false))
                Handler(Looper.getMainLooper()).post {
                    startActivity(
                        Intent(this, MainActivity::class.java).addFlags(
                            Intent.FLAG_ACTIVITY_NEW_TASK or
                                Intent.FLAG_ACTIVITY_CLEAR_TOP or
                                Intent.FLAG_ACTIVITY_SINGLE_TOP,
                        ),
                    )
                }
            }
            return START_NOT_STICKY
        }
        val count = intent?.getIntExtra(EXTRA_COUNT, 1) ?: 1
        val attention = intent?.getIntExtra(EXTRA_ATTENTION, 0) ?: 0
        // A single session is posted as itself instead of a bare "1 个会话":
        // the host name, its state and, when it broke, the reason.
        val address = intent?.getStringExtra(EXTRA_ADDRESS)
        val status = intent?.getStringExtra(EXTRA_STATUS)
        val notification = if (!address.isNullOrBlank() && status != null) {
            SessionKeepAlive.sessionNotification(
                this,
                NoticeRow(
                    address = address,
                    label = intent.getStringExtra(EXTRA_TITLE).orEmpty(),
                    status = status,
                    needsAttention = intent.getBooleanExtra(EXTRA_ALERT, false),
                    detail = intent.getStringExtra(EXTRA_DETAIL).orEmpty(),
                    retryable = intent.getBooleanExtra(EXTRA_RETRY, false),
                ),
                foreground = true,
            )
        } else {
            buildNotification(count, attention)
        }
        if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.UPSIDE_DOWN_CAKE) {
            startForeground(
                NOTIFICATION_ID,
                notification,
                ServiceInfo.FOREGROUND_SERVICE_TYPE_SPECIAL_USE,
            )
        } else {
            startForeground(NOTIFICATION_ID, notification)
        }
        // Never restart empty: after a process kill there is no socket left to
        // keep alive, and the app re-dials the saved session on launch.
        return START_NOT_STICKY
    }

    override fun onBind(intent: Intent?): IBinder? = null

    override fun onDestroy() {
        SessionKeepAlive.onServiceDestroyed()
        if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.N) {
            stopForeground(STOP_FOREGROUND_REMOVE)
        } else {
            @Suppress("DEPRECATION")
            stopForeground(true)
        }
        super.onDestroy()
    }

    private fun buildNotification(count: Int, attention: Int): Notification {
        val open = PendingIntent.getActivity(
            this,
            0,
            Intent(this, MainActivity::class.java)
                .addFlags(Intent.FLAG_ACTIVITY_SINGLE_TOP or Intent.FLAG_ACTIVITY_CLEAR_TOP),
            PendingIntent.FLAG_IMMUTABLE or PendingIntent.FLAG_UPDATE_CURRENT,
        )
        val stopAll = PendingIntent.getService(
            this,
            1,
            Intent(this, SessionKeepAliveService::class.java).setAction(ACTION_STOP_ALL),
            PendingIntent.FLAG_IMMUTABLE or PendingIntent.FLAG_UPDATE_CURRENT,
        )
        return NotificationCompat.Builder(this, SessionKeepAlive.CHANNEL_ID)
            .setSmallIcon(R.drawable.ic_stat_molink)
            .setContentTitle(getString(R.string.keep_alive_title))
            .setContentText(SessionKeepAlive.summaryFor(this, count, attention))
            .setContentIntent(open)
            .setOngoing(true)
            .setSilent(true)
            .setShowWhen(false)
            .setGroup(SessionKeepAlive.GROUP_KEY)
            .setGroupSummary(true)
            .setCategory(NotificationCompat.CATEGORY_SERVICE)
            .setPriority(NotificationCompat.PRIORITY_LOW)
            .addAction(0, getString(R.string.keep_alive_stop_all), stopAll)
            .build()
    }

    companion object {
        const val EXTRA_COUNT = "count"
        const val EXTRA_ATTENTION = "attention"
        const val EXTRA_ADDRESS = "address"
        /// Set only when one session is held: the row that becomes the
        /// foreground notification.
        const val EXTRA_TITLE = "title"
        const val EXTRA_STATUS = "status"
        const val EXTRA_DETAIL = "detail"
        const val EXTRA_ALERT = "alert"
        /// Set when the single session's row should carry 重试 as well.
        const val EXTRA_RETRY = "retry"
        /// Set by a transfer result: open that session on its file browser.
        const val EXTRA_FILES = "files"
        const val ACTION_STOP_ALL = "com.molink.app.STOP_ALL_SESSIONS"
        const val ACTION_STOP_ONE = "com.molink.app.STOP_ONE_SESSION"
        const val ACTION_OPEN = "com.molink.app.OPEN_SESSION"
        const val ACTION_RETRY = "com.molink.app.RETRY_SESSION"
        /// 取消传输 on the running transfer's progress row.
        const val ACTION_CANCEL_TRANSFERS = "com.molink.app.CANCEL_TRANSFERS"
        private const val NOTIFICATION_ID = 0x4D4C
    }
}
