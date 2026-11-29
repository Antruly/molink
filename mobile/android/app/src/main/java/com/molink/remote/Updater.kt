package com.molink.remote

import android.app.DownloadManager
import android.content.BroadcastReceiver
import android.content.Context
import android.content.Intent
import android.content.IntentFilter
import android.net.Uri
import android.os.Build
import android.os.Environment
import android.provider.Settings
import android.widget.Toast
import androidx.core.content.ContextCompat
import androidx.core.content.FileProvider
import org.json.JSONObject
import java.io.File
import java.net.HttpURLConnection
import java.net.URL

/** Semantic version comparison for the release feed; pure Kotlin, unit-tested. */
object Version {
    private fun parts(value: String): List<Int> {
        val cleaned = value.trim().removePrefix("v").removePrefix("V")
        val core = cleaned.substringBefore('-').substringBefore('+')
        return core.split('.').map { it.toIntOrNull() ?: 0 }
    }

    fun isNewer(candidate: String, current: String): Boolean {
        val a = parts(candidate)
        val b = parts(current)
        for (index in 0 until maxOf(a.size, b.size)) {
            val left = a.getOrElse(index) { 0 }
            val right = b.getOrElse(index) { 0 }
            if (left != right) return left > right
        }
        // A pre-release is older than the matching release.
        val candidatePre = candidate.removePrefix("v").contains('-')
        val currentPre = current.removePrefix("v").contains('-')
        if (candidatePre != currentPre) return !candidatePre
        return false
    }
}

/**
 * The Android build updates itself: GitHub is checked directly by the app, the
 * APK goes through DownloadManager, and the system installer is opened with
 * ACTION_VIEW. There is deliberately no "silent install": without root or
 * device-owner privileges Android requires the user to confirm the package
 * installation, so the UI says "download, then tap install".
 */
object Updater {
    const val APK_MIME = "application/vnd.android.package-archive"
    private const val RELEASE_API =
        "https://api.github.com/repos/Antruly/molink/releases/latest"

    data class Release(
        val version: String,
        val name: String,
        val url: String,
        val size: Long,
    )

    /** Result of a check: null means "no newer release" or a failure. */
    sealed class CheckResult {
        data class Newer(val release: Release) : CheckResult()
        object Current : CheckResult()
        data class Failed(val message: String) : CheckResult()
    }

    @Volatile
    private var pending: Pair<Long, Release>? = null
    @Volatile
    private var receiver: BroadcastReceiver? = null

    /** Runs on a background thread; the callback arrives on that thread. */
    fun check(context: Context, currentVersion: String, callback: (CheckResult) -> Unit) {
        Thread {
            callback(runCheck(context, currentVersion))
        }.start()
    }

    private fun runCheck(context: Context, currentVersion: String): CheckResult {
        var connection: HttpURLConnection? = null
        return try {
            connection = (URL(RELEASE_API).openConnection() as HttpURLConnection).apply {
                connectTimeout = 15000
                readTimeout = 20000
                setRequestProperty("User-Agent", "molink/$currentVersion")
                setRequestProperty("Accept", "application/vnd.github+json")
            }
            val status = connection.responseCode
            if (status != 200) {
                return CheckResult.Failed(
                    context.getString(R.string.update_error_http, status),
                )
            }
            val body = connection.inputStream.bufferedReader().use { it.readText() }
            parseRelease(body, currentVersion, context)
        } catch (t: Throwable) {
            CheckResult.Failed(
                context.getString(R.string.update_error_network),
            )
        } finally {
            connection?.disconnect()
        }
    }

    private fun parseRelease(body: String, currentVersion: String, context: Context): CheckResult {
        val root = try {
            JSONObject(body)
        } catch (t: Throwable) {
            return CheckResult.Failed(context.getString(R.string.update_error_parse))
        }
        val tag = root.optString("tag_name").removePrefix("v").removePrefix("V")
        if (tag.isEmpty()) {
            return CheckResult.Failed(context.getString(R.string.update_error_parse))
        }
        if (!Version.isNewer(tag, currentVersion)) return CheckResult.Current
        val assets = root.optJSONArray("assets") ?: return CheckResult.Failed(
            context.getString(R.string.update_error_parse),
        )
        for (index in 0 until assets.length()) {
            val asset = assets.optJSONObject(index) ?: continue
            val name = asset.optString("name")
            val url = asset.optString("browser_download_url")
            if (!name.endsWith(".apk", ignoreCase = true) || url.isEmpty()) continue
            return CheckResult.Newer(
                Release(tag, name, url, asset.optLong("size", 0L)),
            )
        }
        return CheckResult.Failed(context.getString(R.string.update_error_no_apk))
    }

    fun canInstallPackages(context: Context): Boolean {
        return if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.O) {
            context.packageManager.canRequestPackageInstalls()
        } else {
            true
        }
    }

    /** Opens "Install unknown apps" for this app; the user returns manually. */
    fun openInstallSettings(context: Context) {
        if (Build.VERSION.SDK_INT < Build.VERSION_CODES.O) return
        val intent = Intent(Settings.ACTION_MANAGE_UNKNOWN_APP_SOURCES).apply {
            data = Uri.parse("package:${context.packageName}")
            addFlags(Intent.FLAG_ACTIVITY_NEW_TASK)
        }
        try {
            context.startActivity(intent)
        } catch (t: Throwable) {
            Toast.makeText(context, R.string.update_settings_unavailable, Toast.LENGTH_LONG)
                .show()
        }
    }

    /**
     * Enqueues the APK in Download/moLink-<version>.apk and, once the download
     * finishes, opens the system installer. A download that completes while
     * the app is gone still shows the Download notification; tapping it there
     * also reaches the installer.
     */
    fun downloadAndInstall(context: Context, release: Release) {
        val manager = context.getSystemService(Context.DOWNLOAD_SERVICE) as DownloadManager
        val target = Downloads.sanitizeName("moLink-${release.version}.apk")
        val request = DownloadManager.Request(Uri.parse(release.url)).apply {
            setTitle(target)
            setDescription(context.getString(R.string.update_downloading))
            setMimeType(APK_MIME)
            setNotificationVisibility(
                DownloadManager.Request.VISIBILITY_VISIBLE_NOTIFY_COMPLETED,
            )
            setDestinationInExternalPublicDir(Environment.DIRECTORY_DOWNLOADS, target)
            setAllowedOverMetered(true)
            setAllowedOverRoaming(false)
        }
        val id = try {
            manager.enqueue(request)
        } catch (t: Throwable) {
            Toast.makeText(context, R.string.update_download_failed, Toast.LENGTH_LONG)
                .show()
            return
        }
        pending = id to release
        registerCompletion(context.applicationContext, manager)
        Toast.makeText(context, R.string.update_download_started, Toast.LENGTH_SHORT).show()
    }

    private fun registerCompletion(context: Context, manager: DownloadManager) {
        unregisterCompletion(context)
        val newReceiver = object : BroadcastReceiver() {
            override fun onReceive(ctx: Context?, intent: Intent?) {
                if (intent?.action != DownloadManager.ACTION_DOWNLOAD_COMPLETE) return
                val id = intent.getLongExtra(DownloadManager.EXTRA_DOWNLOAD_ID, -1L)
                val entry = pending
                if (entry == null || entry.first != id) return
                pending = null
                unregisterCompletion(context)
                install(context, manager, id, entry.second)
            }
        }
        receiver = newReceiver
        val filter = IntentFilter(DownloadManager.ACTION_DOWNLOAD_COMPLETE)
        try {
            ContextCompat.registerReceiver(
                context,
                newReceiver,
                filter,
                ContextCompat.RECEIVER_EXPORTED,
            )
        } catch (t: Throwable) {
            receiver = null
        }
    }

    private fun unregisterCompletion(context: Context) {
        val current = receiver ?: return
        receiver = null
        try {
            context.unregisterReceiver(current)
        } catch (t: Throwable) {
            // Already unregistered (process restart or double completion).
        }
    }

    private fun install(
        context: Context,
        manager: DownloadManager,
        id: Long,
        release: Release,
    ) {
        val uri = apkUri(context, manager, id, release)
        if (uri == null) {
            Toast.makeText(context, R.string.update_download_failed, Toast.LENGTH_LONG)
                .show()
            return
        }
        val intent = Intent(Intent.ACTION_VIEW).apply {
            setDataAndType(uri, APK_MIME)
            addFlags(Intent.FLAG_GRANT_READ_URI_PERMISSION)
            addFlags(Intent.FLAG_ACTIVITY_NEW_TASK)
        }
        try {
            context.startActivity(intent)
        } catch (t: Throwable) {
            Toast.makeText(context, R.string.update_installer_unavailable, Toast.LENGTH_LONG)
                .show()
        }
    }

    @Suppress("DEPRECATION")
    private fun apkUri(
        context: Context,
        manager: DownloadManager,
        id: Long,
        release: Release,
    ): Uri? {
        if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.Q) {
            // DownloadManager hands back a content:// URI that already carries
            // a read grant; the public Download file is not app-readable on
            // scoped storage, so FileProvider is not the right path here.
            manager.getUriForDownloadedFile(id)?.let { return it }
        }
        val file = File(
            Environment.getExternalStoragePublicDirectory(Environment.DIRECTORY_DOWNLOADS),
            Downloads.sanitizeName("moLink-${release.version}.apk"),
        )
        if (!file.isFile) return null
        return try {
            FileProvider.getUriForFile(
                context,
                "${context.packageName}.fileprovider",
                file,
            )
        } catch (t: Throwable) {
            null
        }
    }
}
