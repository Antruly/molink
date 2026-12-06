package com.molink.app.render

import android.content.Context
import android.graphics.Bitmap
import android.graphics.BitmapFactory
import android.util.Log
import java.io.File
import java.io.FileOutputStream
import java.security.MessageDigest
import java.util.concurrent.Executors
import kotlin.math.max
import kotlin.math.roundToInt
import kotlinx.coroutines.flow.MutableStateFlow
import kotlinx.coroutines.flow.StateFlow
import kotlinx.coroutines.flow.asStateFlow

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
    /// Tile hosts never hand this class a full-screen picture (there is no
    /// texture to read back), so their card thumbnail comes from the tile
    /// renderer already scaled down. Keeping it in its own file means a cold
    /// start still has a card image without pretending it is a full-screen
    /// snapshot the session page could paint.
    private val previewFile = File(dir, keyOf(host) + ".preview.jpg")
    private val writer = Executors.newSingleThreadExecutor { task ->
        Thread(task, "molink-snapshot").apply { isDaemon = true }
    }

    /// The stored picture at card size, for the home page's session cards.
    /// Published from the writer thread (and from the one-time disk load), so
    /// a card updates as soon as the session saves its last frame and no UI
    /// thread ever touches a full-screen bitmap.
    private val _preview = MutableStateFlow<Bitmap?>(null)
    val preview: StateFlow<Bitmap?> = _preview.asStateFlow()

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
            runCatching { _preview.value = previewOf(bitmap) }
                .onFailure { Log.w(TAG, "preview scale failed: ${it.message}") }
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

    /// A card thumbnail handed over already scaled (the tile path). Published
    /// immediately so the home card follows the session even while the page
    /// is open, and written to its own JPEG so a later cold start can show it
    /// without the host sending a picture again.
    fun savePreview(preview: Bitmap) {
        if (!hasContent(preview)) {
            Log.i(TAG, "preview skipped: blank picture")
            return
        }
        _preview.value = preview
        writer.execute {
            runCatching {
                dir.mkdirs()
                val tmp = File(dir, previewFile.name + ".tmp")
                FileOutputStream(tmp).use { out ->
                    preview.compress(Bitmap.CompressFormat.JPEG, 80, out)
                }
                if (!tmp.renameTo(previewFile)) {
                    tmp.copyTo(previewFile, overwrite = true)
                    tmp.delete()
                }
            }.onFailure { Log.w(TAG, "preview save failed: ${it.message}") }
        }
    }

    /// The home page's first look at this host has no live frame to scale, so
    /// it reads the stored JPEG once at card size and keeps it. Call off the
    /// main thread; a second caller gets the cached copy.
    fun ensurePreview(): Bitmap? {
        _preview.value?.let { return it }
        val stored = loadPreview() ?: return null
        _preview.compareAndSet(null, stored)
        return _preview.value
    }

    /// Card size is what an 88 dp thumbnail needs on a 3x screen. `inSampleSize`
    /// keeps the full-screen JPEG from being decoded into memory first. Whichever
    /// of the two files is newer wins: a host that switched between tiles and a
    /// stream leaves one of each, and the older one would show a stale picture
    /// (a stream JPEG is full-screen, a tile preview is already card-sized).
    private fun loadPreview(): Bitmap? {
        val source = when {
            previewFile.isFile && file.isFile ->
                if (previewFile.lastModified() >= file.lastModified()) previewFile else file
            previewFile.isFile -> previewFile
            file.isFile -> file
            else -> return null
        }
        return runCatching {
            val bounds = BitmapFactory.Options().apply { inJustDecodeBounds = true }
            BitmapFactory.decodeFile(source.absolutePath, bounds)
            if (bounds.outWidth <= 0 || bounds.outHeight <= 0) return null
            var sample = 1
            while (bounds.outWidth / (sample * 2) >= PREVIEW_WIDTH) sample *= 2
            val options = BitmapFactory.Options().apply { inSampleSize = sample }
            BitmapFactory.decodeFile(source.absolutePath, options)
        }.getOrNull()
    }

    private fun previewOf(bitmap: Bitmap): Bitmap {
        val height = max(1, (bitmap.height * (PREVIEW_WIDTH.toFloat() / bitmap.width)).roundToInt())
        return Bitmap.createScaledBitmap(bitmap, PREVIEW_WIDTH, height, true)
    }

    fun clear() {
        _preview.value = null
        writer.execute { runCatching { file.delete() } }
        writer.execute { runCatching { previewFile.delete() } }
    }

    private fun keyOf(host: String): String {
        val digest = MessageDigest.getInstance("SHA-1").digest(host.toByteArray())
        return digest.joinToString("") { "%02x".format(it) }
    }

    companion object {
        /// Width of a home-card thumbnail (the card draws it at 88 dp).
        const val PREVIEW_WIDTH = 360
        const val TAG = "MolinkVideo"
    }
}
