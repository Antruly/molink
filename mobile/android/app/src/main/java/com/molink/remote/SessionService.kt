package com.molink.remote

import android.app.Notification
import android.app.NotificationChannel
import android.app.NotificationManager
import android.app.PendingIntent
import android.app.Service
import android.content.Context
import android.content.Intent
import android.content.pm.ServiceInfo
import android.os.Build
import android.os.IBinder
import androidx.core.app.NotificationCompat
import androidx.core.content.ContextCompat

/**
 * Keeps the session process alive while the phone screen is off or another
 * app is in front.
 *
 * The WebView itself stays attached to [MainActivity]; this service only
 * holds a foreground notification so Android does not freeze or kill the
 * process. It is started while the activity is visible (Android 12+ refuses a
 * background start) and stopped from [MainActivity.onDestroy], which is the
 * point where the session really ends.
 */
class SessionService : Service() {

    override fun onCreate() {
        super.onCreate()
        ensureChannel()
    }

    override fun onStartCommand(intent: Intent?, flags: Int, startId: Int): Int {
        if (intent?.action == ACTION_STOP) {
            stopSelf()
            return START_NOT_STICKY
        }
        val host = intent?.getStringExtra(EXTRA_HOST).orEmpty()
        val port = intent?.getIntExtra(EXTRA_PORT, 0) ?: 0
        if (host.isEmpty() || port !in 1..65535) {
            // A malformed start carries no session to keep; do not linger.
            stopSelf()
            return START_NOT_STICKY
        }
        val target = HostTarget(host, port)
        val code = intent?.getStringExtra(EXTRA_CODE).orEmpty()
        val notification = buildNotification(target, code)
        try {
            if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.Q) {
                startForeground(
                    NOTIFICATION_ID,
                    notification,
                    ServiceInfo.FOREGROUND_SERVICE_TYPE_DATA_SYNC,
                )
            } else {
                startForeground(NOTIFICATION_ID, notification)
            }
        } catch (_: Exception) {
            // Android 12+ can still refuse (for example if the activity lost
            // visibility between the start request and this call). Do not
            // crash the session process; it keeps running while visible.
            stopSelf()
            return START_NOT_STICKY
        }
        return START_NOT_STICKY
    }

    override fun onDestroy() {
        stopForeground(Service.STOP_FOREGROUND_REMOVE)
        super.onDestroy()
    }

    override fun onTaskRemoved(rootIntent: Intent?) {
        // Swiping the task away means the user is done with the session; the
        // activity's onDestroy is not guaranteed in that case.
        stopSelf()
        super.onTaskRemoved(rootIntent)
    }

    override fun onBind(intent: Intent?): IBinder? = null

    private fun ensureChannel() {
        if (Build.VERSION.SDK_INT < Build.VERSION_CODES.O) return
        val manager = getSystemService(NotificationManager::class.java) ?: return
        val channel = NotificationChannel(
            CHANNEL_ID,
            getString(R.string.session_channel_name),
            NotificationManager.IMPORTANCE_LOW,
        ).apply {
            description = getString(R.string.session_channel_description)
            setShowBadge(false)
        }
        manager.createNotificationChannel(channel)
    }

    private fun buildNotification(target: HostTarget, code: String): Notification {
        // The verification code is only handed along in memory so tapping the
        // notification can reopen the same session if Android recreated the
        // activity; it is never written to disk.
        val contentIntent = Intent(this, MainActivity::class.java).apply {
            putExtra(MainActivity.EXTRA_HOST, target.host)
            putExtra(MainActivity.EXTRA_PORT, target.port)
            if (code.isNotEmpty()) putExtra(MainActivity.EXTRA_CODE, code)
            addFlags(Intent.FLAG_ACTIVITY_CLEAR_TOP or Intent.FLAG_ACTIVITY_SINGLE_TOP)
        }
        val pending = PendingIntent.getActivity(
            this,
            0,
            contentIntent,
            PendingIntent.FLAG_UPDATE_CURRENT or PendingIntent.FLAG_IMMUTABLE,
        )
        return NotificationCompat.Builder(this, CHANNEL_ID)
            .setSmallIcon(R.drawable.ic_stat_session)
            .setContentTitle(getString(R.string.session_notification_title))
            .setContentText(getString(R.string.session_notification_text, target.authority))
            .setContentIntent(pending)
            .setOngoing(true)
            .setSilent(true)
            .setShowWhen(false)
            .setOnlyAlertOnce(true)
            .setCategory(NotificationCompat.CATEGORY_SERVICE)
            .setPriority(NotificationCompat.PRIORITY_LOW)
            .build()
    }

    companion object {
        private const val CHANNEL_ID = "session"
        private const val NOTIFICATION_ID = 1001
        private const val ACTION_STOP = "com.molink.remote.action.STOP_SESSION"
        private const val EXTRA_HOST = "host"
        private const val EXTRA_PORT = "port"
        private const val EXTRA_CODE = "code"

        /** Starts (or refreshes) the foreground notification. Call it only
         * while [activity] is visible: Android 12+ blocks background starts. */
        fun start(activity: Context, target: HostTarget, code: String) {
            val intent = Intent(activity, SessionService::class.java).apply {
                putExtra(EXTRA_HOST, target.host)
                putExtra(EXTRA_PORT, target.port)
                if (code.isNotEmpty()) putExtra(EXTRA_CODE, code)
            }
            try {
                ContextCompat.startForegroundService(activity, intent)
            } catch (_: Exception) {
                // A blocked foreground-service start must not take the session
                // down with it; the WebView keeps running in the foreground.
            }
        }

        fun stop(context: Context) {
            try {
                context.stopService(Intent(context, SessionService::class.java))
            } catch (_: Exception) {
                // Nothing was running.
            }
        }
    }
}
