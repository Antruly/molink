package com.molink.app.render

import android.content.Context
import android.graphics.Bitmap
import android.graphics.BitmapFactory
import android.util.Log
import java.io.File
import java.io.FileOutputStream
import java.security.MessageDigest
import java.util.concurrent.Executors

/// The last picture this phone saw on a host, kept as a JPEG in the app cache.
///
/// Android may reclaim the process while the app sits in the background. When
/// the task comes back, `rememberSaveable` restores the session and the socket
/// reconnects, but the decoder starts from zero and the screen would be black
/// until the host sends a keyframe. Drawing this snapshot under the session
/// page bridges that gap: the user sees the last frame immediately, then the
/// live picture replaces it. It is also what a deliberately closed app shows
/// while the reconnect notice is up.
///
/// The file is per host address, tiny (one JPEG, no history) and lives only in
/// the cache directory, so the system may clear it at any time.
class SessionSnapshot(private val context: Context, host: String) {
    private val dir = File(context.cacheDir, "last-frame")
    private val file = File(dir, keyOf(host) + ".jpg")
    private val writer = Executors.newSingleThreadExecutor { task ->
        Thread(task, "molink-snapshot").apply { isDaemon = true }
    }

    /// Decode the stored picture, if any. Call off the main thread: decoding a
    /// full-screen JPEG is a few milliseconds of disk and CPU work.
    fun load(): Bitmap? {
        if (!file.isFile) return null
        return runCatching { BitmapFactory.decodeFile(file.absolutePath) }.getOrNull()
    }

    /// Keep the given picture as the new snapshot. The bitmap comes from
    /// `TextureView.getBitmap()`, so it is ours to compress on a worker thread.
    /// A texture read back after its window is gone returns an all-black
    /// frame; keeping that would replace a good snapshot with a blank one, so
    /// an empty picture is dropped at the door.
    fun save(bitmap: Bitmap) {
        if (!hasContent(bitmap)) {
            Log.i(TAG, "snapshot skipped: blank frame")
            return
        }
        writer.execute {
            runCatching {
                dir.mkdirs()
                val tmp = File(dir, file.name + ".tmp")
                FileOutputStream(tmp).use { out ->
                    bitmap.compress(Bitmap.CompressFormat.JPEG, 82, out)
                }
                if (!tmp.renameTo(file)) {
                    tmp.copyTo(file, overwrite = true)
                    tmp.delete()
                }
            }.onFailure { Log.w(TAG, "snapshot save failed: ${it.message}") }
        }
    }

    /// A 16x16 sample is enough to tell a real picture from the black buffer
    /// a torn-down texture hands out; it costs a few hundred pixels once per
    /// background transition.
    private fun hasContent(bitmap: Bitmap): Boolean {
        val sample = runCatching { Bitmap.createScaledBitmap(bitmap, 16, 16, false) }
            .getOrNull() ?: return false
        for (y in 0 until sample.height) {
            for (x in 0 until sample.width) {
                val color = sample.getPixel(x, y)
                val r = android.graphics.Color.red(color)
                val g = android.graphics.Color.green(color)
                val b = android.graphics.Color.blue(color)
                if (r + g + b > 8) return true
            }
        }
        return false
    }

    fun clear() {
        writer.execute { runCatching { file.delete() } }
    }

    private fun keyOf(host: String): String {
        val digest = MessageDigest.getInstance("SHA-1").digest(host.toByteArray())
        return digest.joinToString("") { "%02x".format(it) }
    }

    private companion object {
        const val TAG = "MolinkVideo"
    }
}
