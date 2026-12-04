package com.molink.app

import android.app.Application
import android.app.NotificationChannel
import android.app.NotificationManager
import android.content.Context
import android.os.Build

/// The process-level owner of the live sessions. The sockets live here rather
/// than in the activity, so leaving the app (home, recents, task swipe) keeps
/// them connected: the UI only binds to this registry. The foreground service
/// (see SessionKeepAliveService) keeps the process alive while it has sessions.
class MoLinkApplication : Application() {

    /// Created on first use; the UI takes the same instance on every activity
    /// recreation, so a rotation or a return to the app never reconnects.
    internal val registry: SessionRegistry by lazy { SessionRegistry(this) }

    override fun onCreate() {
        super.onCreate()
        SessionKeepAlive.ensureChannel(this)
    }
}

internal object SessionKeepAlive {
    const val CHANNEL_ID = "molink_sessions"

    @Volatile
    private var running = false

    fun ensureChannel(context: Context) {
        if (Build.VERSION.SDK_INT < Build.VERSION_CODES.O) return
        val manager = context.getSystemService(NotificationManager::class.java) ?: return
        if (manager.getNotificationChannel(CHANNEL_ID) != null) return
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

    /// Start (or refresh) the keep-alive service. The first call promotes the
    /// process to a foreground service, which is what survives the task being
    /// swiped away; later calls only update the session count in the
    /// notification, and never need the foreground-start exemption twice.
    fun update(context: Context, sessions: Int) {
        if (sessions <= 0) {
            stop(context)
            return
        }
        ensureChannel(context)
        val intent = android.content.Intent(context, SessionKeepAliveService::class.java)
            .putExtra(SessionKeepAliveService.EXTRA_COUNT, sessions)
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
    }

    fun stop(context: Context) {
        context.stopService(android.content.Intent(context, SessionKeepAliveService::class.java))
        running = false
    }

    fun onServiceDestroyed() {
        running = false
    }
}
