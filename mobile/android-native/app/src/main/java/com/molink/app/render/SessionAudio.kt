package com.molink.app.render

import android.media.AudioAttributes
import android.media.AudioFormat
import android.media.AudioTrack
import android.util.Log
import java.util.concurrent.LinkedBlockingQueue
import java.util.concurrent.TimeUnit

/// One PCM stream shape, as the host announces it in `welcome.audio_format`
/// (`sample_rate`, `channels`, `bits`) or in the `audio started` reply. The
/// host sends interleaved little-endian PCM, so the byte rate is all the
/// player needs. Kept a plain data class so the acceptance rules are testable
/// without an Android device.
data class AudioSpec(val sampleRate: Int, val channels: Int, val bits: Int) {
    val bytesPerFrame: Int get() = channels * (bits / 8)
    val bytesPerSecond: Int get() = sampleRate * bytesPerFrame

    /// `AudioTrack` is built in 16-bit mode only, which is what the host's
    /// capture path produces. A host that announces anything else gets a
    /// readable notice instead of a track that plays noise.
    val supported: Boolean
        get() = bits == 16 && (channels == 1 || channels == 2) && sampleRate in 8000..192000

    fun label(): String = "$sampleRate Hz · " + when (channels) {
        1 -> "单声道"
        2 -> "立体声"
        else -> "${channels} 声道"
    }
}

/// Plays the host's desktop audio. `MediaCodec`-style decoding is not needed:
/// the host's audio hub already delivers 16-bit PCM, so this is an
/// `AudioTrack` in stream mode fed from a small queue.
///
/// The socket reader must never block on the audio device: a slow `write()`
/// there would stall frame delivery. Packets are therefore queued and a
/// dedicated writer thread does the blocking write. A queue that fills up
/// drops its oldest chunk, which keeps latency bounded instead of playing
/// further and further behind the picture.
class SessionAudio {
    private val queue = LinkedBlockingQueue<ByteArray>(QUEUE_CHUNKS)
    @Volatile private var running = false
    private var writer: Thread? = null
    private var track: AudioTrack? = null
    @Volatile private var spec: AudioSpec? = null
    private var packetCount = 0L
    private var bytesWritten = 0L
    private var droppedCount = 0L

    /// Starts (or restarts) playback for one format. A format the phone cannot
    /// play leaves no track and says why in the log; the connection turns that
    /// into a panel notice.
    @Synchronized
    fun start(spec: AudioSpec) {
        stop()
        if (!spec.supported) {
            Log.w(TAG, "audio format unsupported: ${spec.label()} ${spec.bits}bit")
            return
        }
        val channelMask =
            if (spec.channels == 2) AudioFormat.CHANNEL_OUT_STEREO else AudioFormat.CHANNEL_OUT_MONO
        val minBuffer = AudioTrack.getMinBufferSize(
            spec.sampleRate,
            channelMask,
            AudioFormat.ENCODING_PCM_16BIT,
        )
        if (minBuffer <= 0) {
            Log.w(TAG, "no AudioTrack buffer for ${spec.label()} (min=$minBuffer)")
            return
        }
        // ~200 ms of audio keeps the track fed across a slow frame batch without
        // adding a noticeable delay to the picture.
        val bufferBytes = maxOf(minBuffer, spec.bytesPerSecond / 5)
        val created = try {
            AudioTrack.Builder()
                .setAudioAttributes(
                    AudioAttributes.Builder()
                        .setUsage(AudioAttributes.USAGE_MEDIA)
                        .setContentType(AudioAttributes.CONTENT_TYPE_MOVIE)
                        .build(),
                )
                .setAudioFormat(
                    AudioFormat.Builder()
                        .setEncoding(AudioFormat.ENCODING_PCM_16BIT)
                        .setSampleRate(spec.sampleRate)
                        .setChannelMask(channelMask)
                        .build(),
                )
                .setBufferSizeInBytes(bufferBytes)
                .setTransferMode(AudioTrack.MODE_STREAM)
                .build()
        } catch (e: Throwable) {
            Log.w(TAG, "AudioTrack build failed: ${e.message}")
            null
        }
        if (created == null || created.state != AudioTrack.STATE_INITIALIZED) {
            created?.release()
            Log.w(TAG, "AudioTrack not initialized for ${spec.label()}")
            return
        }
        created.play()
        track = created
        this.spec = spec
        running = true
        writer = Thread({ writerLoop(created) }, "molink-audio").apply {
            isDaemon = true
            start()
        }
        Log.i(TAG, "track started ${spec.sampleRate}Hz ${spec.channels}ch buffer=${bufferBytes}B")
    }

    /// Hands one host packet to the writer. Never blocks the socket reader.
    fun feed(pcm: ByteArray, resume: Boolean) {
        if (!running) return
        if (resume) {
            // The host's silence gate reopened: anything still queued belongs
            // to before the gap and would play stale audio.
            queue.clear()
        }
        packetCount += 1
        if (!queue.offer(pcm)) {
            queue.poll()
            queue.offer(pcm)
            droppedCount += 1
        }
        if (packetCount % 100L == 0L) {
            Log.i(
                TAG,
                "audio packets=$packetCount bytes=$bytesWritten dropped=$droppedCount " +
                    "queued=${queue.size}",
            )
        }
    }

    /// Drops buffered audio without tearing the track down (host resume).
    fun clearBuffer() {
        queue.clear()
    }

    @Synchronized
    fun stop() {
        running = false
        queue.clear()
        writer?.let { runCatching { it.join(400) } }
        writer = null
        track?.let { audio ->
            runCatching { audio.pause() }
            runCatching { audio.flush() }
            runCatching { audio.release() }
            Log.i(TAG, "track stopped after $packetCount packets ($bytesWritten bytes)")
        }
        track = null
        spec = null
    }

    private fun writerLoop(audio: AudioTrack) {
        while (running) {
            val chunk = try {
                queue.poll(200, TimeUnit.MILLISECONDS)
            } catch (e: InterruptedException) {
                return
            } ?: continue
            if (!running) return
            val written = try {
                audio.write(chunk, 0, chunk.size, AudioTrack.WRITE_BLOCKING)
            } catch (e: Throwable) {
                Log.w(TAG, "audio write failed: ${e.message}")
                -1
            }
            if (written > 0) bytesWritten += written
        }
    }

    private companion object {
        const val TAG = "MolinkAudio"
        const val QUEUE_CHUNKS = 16
    }
}
