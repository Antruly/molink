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

/// Keeps the process (and therefore every open session socket) alive after the
/// user leaves the app. The sessions themselves live in the Application; this
/// service only promotes the process to a foreground one and gives the user a
/// way back in and a single place to hang every session up.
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
        val count = intent?.getIntExtra(EXTRA_COUNT, 1) ?: 1
        val notification = buildNotification(count)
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

    private fun buildNotification(count: Int): Notification {
        val open = PendingIntent.getActivity(
            this,
            0,
            Intent(this, MainActivity::class.java),
            PendingIntent.FLAG_IMMUTABLE or PendingIntent.FLAG_UPDATE_CURRENT,
        )
        val stopAll = PendingIntent.getService(
            this,
            1,
            Intent(this, SessionKeepAliveService::class.java).setAction(ACTION_STOP_ALL),
            PendingIntent.FLAG_IMMUTABLE or PendingIntent.FLAG_UPDATE_CURRENT,
        )
        val text = if (count == 1) {
            getString(R.string.keep_alive_one)
        } else {
            getString(R.string.keep_alive_many, count)
        }
        return NotificationCompat.Builder(this, SessionKeepAlive.CHANNEL_ID)
            .setSmallIcon(R.drawable.ic_stat_molink)
            .setContentTitle(getString(R.string.keep_alive_title))
            .setContentText(text)
            .setContentIntent(open)
            .setOngoing(true)
            .setSilent(true)
            .setShowWhen(false)
            .setCategory(NotificationCompat.CATEGORY_SERVICE)
            .setPriority(NotificationCompat.PRIORITY_LOW)
            .addAction(0, getString(R.string.keep_alive_stop_all), stopAll)
            .build()
    }

    companion object {
        const val EXTRA_COUNT = "count"
        const val ACTION_STOP_ALL = "com.molink.app.STOP_ALL_SESSIONS"
        private const val NOTIFICATION_ID = 0x4D4C
    }
}
