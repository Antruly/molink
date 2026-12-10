package com.molink.app.render

import android.media.MediaCodec
import android.media.MediaFormat
import android.util.Log
import android.view.Surface
import com.molink.app.net.Molk
import java.util.concurrent.LinkedBlockingQueue
import java.util.concurrent.TimeUnit
import java.util.concurrent.atomic.AtomicLong

/// The low-delay video path: the host encodes one VP9/H.264 stream per viewer
/// and sends each access unit as a single-tile `frame` packet. This class feeds
/// those units to `MediaCodec`, which paints straight onto the `SurfaceView`
/// surface; the compositor scales the surface to the on-screen picture
/// rectangle, so the app never touches the pixels.
///
/// A stream is stateful: a delta only decodes on top of the picture the host
/// encoded it against. Everything before the first keyframe is therefore
/// dropped, and every keyframe starts a fresh chain (`flush()`), exactly like
/// the web client's stream reset.
///
/// The decoder is created on the first stream frame, because the codec the host
/// picks (VP9 or H.264) is not known before then. All MediaCodec work runs on
/// one worker thread: the API is not thread-safe and the socket thread must
/// never block on a slow decoder.
class VideoDecoder {
    private sealed interface Command {
        data class Attach(val surface: Surface, val width: Int, val height: Int) : Command
        data object Detach : Command
        data class Frame(val codec: Int, val bytes: ByteArray, val keyframe: Boolean) : Command
        data object Shutdown : Command
    }

    private val queue = LinkedBlockingQueue<Command>()
    private val worker = Thread(::loop, "molink-video").apply {
        isDaemon = true
        start()
    }

    /// Output size of the decoder, known once the stream decodes; the session
    /// screen uses it for the picture rectangle.
    @Volatile var width = 0
        private set
    @Volatile var height = 0
        private set

    /// "vp9" / "h264" while a stream is live, empty on the tile path.
    @Volatile var lastCodec = ""
        private set

    /// Why the last configure/decode attempt failed, for the status line.
    @Volatile var lastError: String? = null
        private set

    val decodedFrames = AtomicLong()
    val droppedFrames = AtomicLong()
    val emptyFrames = AtomicLong()

    /// A surface of the right size is ready. The codec is picked from the
    /// first frame that arrives.
    fun attach(surface: Surface, width: Int, height: Int) {
        queue.offer(Command.Attach(surface, width, height))
    }

    fun detach() {
        queue.offer(Command.Detach)
    }

    /// One access unit from a single-tile stream frame.
    fun submit(codec: Int, bytes: ByteArray, keyframe: Boolean) {
        if (bytes.isEmpty()) {
            emptyFrames.incrementAndGet()
            return
        }
        queue.offer(Command.Frame(codec, bytes, keyframe))
    }

    fun noteEmpty() {
        emptyFrames.incrementAndGet()
    }

    fun release() {
        queue.offer(Command.Shutdown)
    }

    private fun loop() {
        var codec: MediaCodec? = null
        var codecKind = -1
        var surface: Surface? = null
        var surfaceWidth = 0
        var surfaceHeight = 0
        var awaitingKeyframe = true
        var hasPicture = false
        var presentationUs = 0L
        val info = MediaCodec.BufferInfo()

        while (true) {
            val command = queue.poll(5, TimeUnit.MILLISECONDS)
            if (command is Command.Shutdown) {
                codec?.let { releaseQuietly(it) }
                return
            }
            if (command != null) {
                when (command) {
                    is Command.Attach -> {
                        val same = codec != null && surface === command.surface &&
                            surfaceWidth == command.width && surfaceHeight == command.height
                        if (!same) {
                            codec?.let { releaseQuietly(it) }
                            codec = null
                            codecKind = -1
                            lastCodec = ""
                            awaitingKeyframe = true
                            hasPicture = false
                            Log.i(TAG, "surface ${command.width}x${command.height} ready")
                        }
                        surface = command.surface
                        surfaceWidth = command.width
                        surfaceHeight = command.height
                    }
                    is Command.Detach -> {
                        codec?.let { releaseQuietly(it) }
                        codec = null
                        codecKind = -1
                        surface = null
                        lastCodec = ""
                        awaitingKeyframe = true
                        hasPicture = false
                    }
                    is Command.Frame -> {
                        val target = surface
                        if (target == null) {
                            droppedFrames.incrementAndGet()
                            continue
                        }
                        // A reconnected host may pick a different codec for the
                        // same viewer; the old decoder cannot take a VP9 frame
                        // if it was configured for H.264.
                        if (codec != null && codecKind != command.codec) {
                            releaseQuietly(codec)
                            codec = null
                            codecKind = -1
                            lastCodec = ""
                            awaitingKeyframe = true
                            hasPicture = false
                        }
                        if (codec == null) {
                            codec = create(command.codec, target, surfaceWidth, surfaceHeight)
                            codecKind = command.codec
                            if (codec == null) {
                                // Keep the surface; the next frame retries, so a
                                // decoder that failed to initialise once (for
                                // example while the surface was being resized)
                                // does not black out the session for good.
                                droppedFrames.incrementAndGet()
                                continue
                            }
                            lastCodec = codecName(command.codec)
                        }
                        val decoder = codec
                        if (command.keyframe) {
                            feedKeyframe(decoder, command.bytes, hasPicture)
                            awaitingKeyframe = false
                            presentationUs = 0
                        } else if (awaitingKeyframe) {
                            // A delta has no reference picture yet; the host
                            // sends a keyframe when a stream starts or after
                            // the chain breaks.
                            droppedFrames.incrementAndGet()
                        } else {
                            presentationUs += 16_667
                            if (!feed(decoder, command.bytes, false, presentationUs)) {
                                droppedFrames.incrementAndGet()
                            }
                        }
                    }
                    is Command.Shutdown -> Unit
                }
            }
            val decoder = codec ?: continue
            if (drain(decoder, info)) hasPicture = true
        }
    }

    private fun feedKeyframe(codec: MediaCodec, bytes: ByteArray, alreadyDecoded: Boolean) {
        // A keyframe re-anchors the chain; anything queued from the old one
        // must not be decoded on top of it. The first keyframe must not flush:
        // some decoders drop their surface binding when flushed before the
        // first output, which leaves the SurfaceView black for the session.
        if (alreadyDecoded) runCatching { codec.flush() }
        if (!feed(codec, bytes, true, 0)) droppedFrames.incrementAndGet()
    }

    private fun feed(codec: MediaCodec, bytes: ByteArray, keyframe: Boolean, ptsUs: Long): Boolean {
        return try {
            val index = codec.dequeueInputBuffer(8_000)
            if (index < 0) return false
            val buffer = codec.getInputBuffer(index) ?: return false
            buffer.clear()
            buffer.put(bytes)
            val flags = if (keyframe) MediaCodec.BUFFER_FLAG_KEY_FRAME else 0
            codec.queueInputBuffer(index, 0, bytes.size, ptsUs, flags)
            true
        } catch (e: MediaCodec.CodecException) {
            Log.w(TAG, "input rejected: ${e.diagnosticInfo}", e)
            lastError = e.diagnosticInfo
            false
        } catch (e: IllegalStateException) {
            Log.w(TAG, "decoder not accepting input: ${e.message}")
            lastError = e.message
            false
        }
    }

    private fun drain(codec: MediaCodec, info: MediaCodec.BufferInfo): Boolean {
        var painted = false
        while (true) {
            val result = try {
                codec.dequeueOutputBuffer(info, 0)
            } catch (e: MediaCodec.CodecException) {
                Log.w(TAG, "output failed: ${e.diagnosticInfo}", e)
                lastError = e.diagnosticInfo
                return painted
            } catch (e: IllegalStateException) {
                Log.w(TAG, "decoder stopped: ${e.message}")
                return painted
            }
            when {
                result >= 0 -> {
                    // true = render on the surface. The compositor shows it in
                    // the SurfaceView's rect, which the screen sizes to the
                    // host's aspect ratio.
                    codec.releaseOutputBuffer(result, true)
                    painted = true
                    val count = decodedFrames.incrementAndGet()
                    if (count == 1L) {
                        Log.i(TAG, "first picture painted (${System.identityHashCode(codec)})")
                    }
                    if (count % 60L == 0L) {
                        Log.i(
                            TAG,
                            "decoded=$count dropped=${droppedFrames.get()} " +
                                "empty=${emptyFrames.get()} ${width}x$height $lastCodec",
                        )
                    }
                }
                result == MediaCodec.INFO_OUTPUT_FORMAT_CHANGED -> {
                    val format = codec.outputFormat
                    width = format.getInteger(MediaFormat.KEY_WIDTH)
                    height = format.getInteger(MediaFormat.KEY_HEIGHT)
                    Log.i(TAG, "decoder output ${width}x${height} $lastCodec")
                }
                result == MediaCodec.INFO_OUTPUT_BUFFERS_CHANGED -> Unit
                else -> return painted
            }
        }
    }

    private fun create(kind: Int, target: Surface, frameWidth: Int, frameHeight: Int): MediaCodec? {
        val mime = when (kind) {
            Molk.CODEC_AV1_STREAM -> MediaFormat.MIMETYPE_VIDEO_AV1
            Molk.CODEC_VP9_STREAM -> MediaFormat.MIMETYPE_VIDEO_VP9
            Molk.CODEC_VP8_STREAM -> MediaFormat.MIMETYPE_VIDEO_VP8
            Molk.CODEC_H264_STREAM -> MediaFormat.MIMETYPE_VIDEO_AVC
            else -> {
                lastError = "不支持的视频编码"
                return null
            }
        }
        return try {
            val w = if (sizeValid(frameWidth)) frameWidth else 1920
            val h = if (sizeValid(frameHeight)) frameHeight else 1080
            val format = MediaFormat.createVideoFormat(mime, w, h)
            val decoder = MediaCodec.createDecoderByType(mime)
            decoder.configure(format, target, null, 0)
            decoder.start()
            lastError = null
            Log.i(TAG, "decoder started $mime ${w}x$h")
            decoder
        } catch (e: Exception) {
            Log.w(TAG, "cannot start $mime: ${e.message}")
            lastError = e.message
            null
        }
    }

    private fun sizeValid(value: Int): Boolean = value > 0 && value < 16384

    private fun releaseQuietly(codec: MediaCodec) {
        runCatching { codec.stop() }
        runCatching { codec.release() }
    }

    private fun codecName(kind: Int): String = when (kind) {
        Molk.CODEC_AV1_STREAM -> "av1"
        Molk.CODEC_VP9_STREAM -> "vp9"
        Molk.CODEC_VP8_STREAM -> "vp8"
        Molk.CODEC_H264_STREAM -> "h264"
        else -> ""
    }

    private companion object {
        const val TAG = "MolinkVideo"
    }
}
