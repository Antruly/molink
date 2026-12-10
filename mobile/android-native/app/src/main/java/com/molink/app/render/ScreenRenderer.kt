package com.molink.app.render

import android.graphics.Bitmap
import android.graphics.Canvas
import android.graphics.Paint
import android.util.Log
import com.molink.app.net.Molk
import com.molink.app.net.PixelLayout
import com.molink.app.net.ScreenFrame
import com.molink.app.net.TileData
import kotlinx.coroutines.flow.MutableStateFlow
import kotlinx.coroutines.flow.StateFlow
import kotlinx.coroutines.flow.asStateFlow
import kotlin.math.max
import kotlin.math.roundToInt
import java.util.zip.Inflater

/// The remote picture: one `Bitmap` the decoder threads paint into and the
/// Compose canvas blits out. Kept outside the composable so a frame does not
/// allocate or rebuild UI state; only `version` changes, and the canvas
/// re-draws when it does.
///
/// A tile-delta frame is painted over the previous picture, so the bitmap is
/// persistent. A resolution change needs a keyframe: painting a delta into a
/// buffer of another size would be garbage.
class ScreenRenderer {
    private val lock = Any()
    private var bitmap: Bitmap? = null
    private var scratch = IntArray(0)
    private val inflater = Inflater()
    private val paint = Paint(Paint.FILTER_BITMAP_FLAG)

    /// Bumped after every applied frame. Frames are painted on the socket
    /// thread, so this is a StateFlow rather than Compose state: the session
    /// page mirrors it into a local state on the UI thread, and the canvas
    /// reads that inside the draw scope so a repaint does not recompose
    /// anything.
    private val _version = MutableStateFlow(0L)
    val version: StateFlow<Long> = _version.asStateFlow()

    var width = 0
        private set
    var height = 0
        private set
    var lastSeq = 0L
        private set
    var paintedFrames = 0L
        private set
    var emptyFrames = 0L
        private set
    var lastCodec = ""
        private set

    /// Applies one frame. Returns true when pixels changed.
    fun apply(frame: ScreenFrame): Boolean {
        val layout = Molk.pixelLayout(frame.codec)
        if (layout == null) {
            // A stream frame (H.264/VP9) — the tile path cannot paint it and
            // this build does not advertise those capabilities yet.
            return false
        }
        if (frame.tiles.isEmpty()) {
            synchronized(lock) { emptyFrames += 1; lastSeq = frame.frameSeq }
            return false
        }
        synchronized(lock) {
            var bmp = bitmap
            if (bmp == null || bmp.width != frame.width || bmp.height != frame.height) {
                if (!frame.keyframe) {
                    // A delta without a matching picture: ask for a keyframe
                    // next pull rather than paint into a wrong-sized buffer.
                    return false
                }
                bmp = Bitmap.createBitmap(frame.width, frame.height, Bitmap.Config.ARGB_8888)
                bmp.eraseColor(0xFF000000.toInt())
                bitmap = bmp
                width = frame.width
                height = frame.height
            }
            var painted = 0
            for (tile in frame.tiles) {
                if (tile.w == 0 || tile.h == 0) continue
                val pixels = expand(frame.codec, tile) ?: continue
                bmp.setPixels(pixels, 0, tile.w, tile.x, tile.y, tile.w, tile.h)
                painted += 1
            }
            lastSeq = frame.frameSeq
            lastCodec = Molk.codecName(frame.codec)
            if (painted == 0) return false
            paintedFrames += 1
            // A plain counter, published through a StateFlow: Compose state
            // cannot be touched from this thread (a cold start threw
            // "state that was created after the snapshot was taken" and
            // OkHttp turned it into a socket failure), while a StateFlow is
            // safe from any thread. The canvas re-draws on the UI collector.
            _version.value = _version.value + 1
            return true
        }
    }

    /// Called from the UI thread inside the draw pass; the lock keeps a tile
    /// write from racing the blit.
    fun draw(canvas: Canvas, dst: android.graphics.RectF) {
        synchronized(lock) {
            val bmp = bitmap ?: return
            canvas.drawBitmap(bmp, null, dst, paint)
        }
    }

    fun hasPicture(): Boolean = synchronized(lock) { bitmap != null }

    /// A small copy of the current tile picture for the home page's session
    /// card. A host that only sends tiles never paints a TextureView, so the
    /// texture readback in the session page cannot see its picture; scaling
    /// the persistent bitmap is the only way to show what the card holds.
    /// Runs under the same lock as `apply`, so the copy is never half a frame.
    fun preview(maxWidth: Int): Bitmap? {
        synchronized(lock) {
            val bmp = bitmap ?: return null
            if (maxWidth <= 0 || bmp.width <= maxWidth) {
                return bmp.copy(bmp.config ?: Bitmap.Config.ARGB_8888, false)
            }
            val height = max(1, (bmp.height * (maxWidth.toFloat() / bmp.width)).roundToInt())
            return Bitmap.createScaledBitmap(bmp, maxWidth, height, true)
        }
    }

    fun reset() {
        synchronized(lock) {
            bitmap?.recycle()
            bitmap = null
            width = 0
            height = 0
            lastSeq = 0
            paintedFrames = 0
            emptyFrames = 0
            lastCodec = ""
            _version.value = 0
        }
    }

    /// A tile body is either raw pixels or a zlib stream (when this client
    /// advertised `tile_deflate`); expand either into ARGB ints for
    /// `Bitmap.setPixels`.
    private fun expand(codec: Int, tile: TileData): IntArray? {
        val layout = Molk.pixelLayout(codec) ?: return null
        val pixels = tile.w * tile.h
        val bpp = Molk.bytesPerPixel(layout)
        // A deflated tile is small on the wire; the size that must match is
        // the inflated one, so the raw check only applies to uncompressed
        // bodies.
        val deflated = Molk.isDeflated(codec)
        if (!deflated && tile.data.size < pixels * bpp) return null
        val bytes = if (deflated) inflate(tile.data, pixels * bpp) ?: return null else tile.data
        if (bytes.size < pixels * bpp) return null
        if (scratch.size != pixels) scratch = IntArray(pixels)
        val out = scratch
        when (layout) {
            PixelLayout.BGRA -> {
                var j = 0
                for (i in 0 until pixels) {
                    // Little-endian BGRA word -> opaque ARGB.
                    val b = bytes[j].toInt() and 0xff
                    val g = bytes[j + 1].toInt() and 0xff
                    val r = bytes[j + 2].toInt() and 0xff
                    out[i] = (0xff shl 24) or (r shl 16) or (g shl 8) or b
                    j += 4
                }
            }
            PixelLayout.RGB24 -> {
                var j = 0
                for (i in 0 until pixels) {
                    val r = bytes[j].toInt() and 0xff
                    val g = bytes[j + 1].toInt() and 0xff
                    val b = bytes[j + 2].toInt() and 0xff
                    out[i] = (0xff shl 24) or (r shl 16) or (g shl 8) or b
                    j += 3
                }
            }
            PixelLayout.RGB565 -> {
                var j = 0
                for (i in 0 until pixels) {
                    val v = (bytes[j].toInt() and 0xff) or ((bytes[j + 1].toInt() and 0xff) shl 8)
                    // Bit-replicate so full white stays white.
                    val r = ((v shr 11) and 0x1f) * 255 / 31
                    val g = ((v shr 5) and 0x3f) * 255 / 63
                    val b = (v and 0x1f) * 255 / 31
                    out[i] = (0xff shl 24) or (r shl 16) or (g shl 8) or b
                    j += 2
                }
            }
            PixelLayout.GRAY8 -> {
                for (i in 0 until pixels) {
                    val v = bytes[i].toInt() and 0xff
                    out[i] = (0xff shl 24) or (v shl 16) or (v shl 8) or v
                }
            }
        }
        return out
    }

    private fun inflate(data: ByteArray, expected: Int): ByteArray? {
        try {
            inflater.reset()
            inflater.setInput(data)
            val out = ByteArray(expected)
            var written = 0
            while (written < expected && !inflater.finished() && !inflater.needsInput()) {
                val n = inflater.inflate(out, written, expected - written)
                if (n == 0) break
                written += n
            }
            if (written != expected) {
                Log.w(TAG, "inflate short: $written/$expected")
                return null
            }
            return out
        } catch (e: Exception) {
            // A raw (non-zlib) stream or a corrupt tile: drop the tile, keep
            // the frame; the next keyframe repairs the picture.
            Log.w(TAG, "inflate failed: ${e.message}")
            return null
        } finally {
            inflater.reset()
        }
    }

    private companion object {
        const val TAG = "MolinkRender"
    }
}
