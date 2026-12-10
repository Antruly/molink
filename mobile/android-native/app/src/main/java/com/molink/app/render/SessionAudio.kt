package com.molink.app.render

import android.content.Context
import android.media.AudioAttributes
import android.media.AudioFocusRequest
import android.media.AudioFormat
import android.media.AudioManager
import android.media.AudioTrack
import android.os.Handler
import android.os.Looper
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
/// What the player did because the phone's audio focus moved. The connection
/// turns these into panel copy; the player itself never sends protocol
/// messages.
enum class AudioFocusEvent {
    /// A call or another brief interruption paused the track; the stream is
    /// still flowing and a gain resumes it.
    Paused,

    /// Another app now owns audio: playback stays off until the user asks for
    /// it again.
    PausedForGood,

    /// Focus came back and playback continues.
    Resumed,
}

class SessionAudio(
    context: Context,
    /// Called on the main thread whenever focus pauses or resumes playback.
    private val onFocus: (AudioFocusEvent) -> Unit = {},
) {
    private val queue = LinkedBlockingQueue<ByteArray>(QUEUE_CHUNKS)
    private val audioManager =
        context.applicationContext.getSystemService(Context.AUDIO_SERVICE) as? AudioManager
    private val mainHandler = Handler(Looper.getMainLooper())
    private val focusListener = AudioManager.OnAudioFocusChangeListener { change -> handleFocus(change) }
    private var focusRequest: AudioFocusRequest? = null
    private var focusHeld = false
    @Volatile private var running = false
    /// Focus paused playback but the track and the host stream are still here;
    /// the writer drops packets instead of playing them, so a call does not
    /// leave seconds of stale audio queued for afterwards.
    @Volatile private var suspended = false
    private var ducked = false
    private var writer: Thread? = null
    private var track: AudioTrack? = null
    @Volatile private var spec: AudioSpec? = null
    private var packetCount = 0L
    private var bytesWritten = 0L
    private var droppedCount = 0L

    /// Starts (or restarts) playback for one format. A format the phone cannot
    /// play, or audio the system will not hand over, leaves no track and says
    /// why in the log; the connection turns that into a panel notice.
    @Synchronized
    fun start(spec: AudioSpec): Boolean {
        stop()
        if (!spec.supported) {
            Log.w(TAG, "audio format unsupported: ${spec.label()} ${spec.bits}bit")
            return false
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
            return false
        }
        // Ask the phone for audio before building a track: a call or another
        // media app may already own it, and playing over a call is worse than
        // a panel notice saying the sound is busy.
        if (!requestFocus()) {
            Log.w(TAG, "audio focus refused for ${spec.label()}")
            return false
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
            releaseFocus()
            Log.w(TAG, "AudioTrack not initialized for ${spec.label()}")
            return false
        }
        created.play()
        track = created
        this.spec = spec
        suspended = false
        ducked = false
        running = true
        writer = Thread({ writerLoop(created) }, "molink-audio").apply {
            isDaemon = true
            start()
        }
        Log.i(
            TAG,
            "track started ${spec.sampleRate}Hz ${spec.channels}ch buffer=${bufferBytes}B " +
                "focus=$focusHeld",
        )
        return true
    }

    /// Hands one host packet to the writer. Never blocks the socket reader.
    fun feed(pcm: ByteArray, resume: Boolean) {
        if (!running) return
        if (resume) {
            // The host's silence gate reopened: anything still queued belongs
            // to before the gap and would play stale audio.
            queue.clear()
        }
        // While a call holds focus the packets are dropped, not queued: they
        // would otherwise play as a burst when the call ends.
        if (suspended) return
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
        suspended = false
        ducked = false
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
        releaseFocus()
    }

    /// Asks the phone for media audio. Requesting `AUDIOFOCUS_GAIN` is the
    /// honest thing for a remote desktop: the user opened sound, so the music
    /// app in the background should pause rather than mixing with it.
    private fun requestFocus(): Boolean {
        val manager = audioManager ?: return true
        if (focusHeld) return true
        val request = focusRequest ?: AudioFocusRequest.Builder(AudioManager.AUDIOFOCUS_GAIN)
            .setAudioAttributes(
                AudioAttributes.Builder()
                    .setUsage(AudioAttributes.USAGE_MEDIA)
                    .setContentType(AudioAttributes.CONTENT_TYPE_MOVIE)
                    .build(),
            )
            .setWillPauseWhenDucked(false)
            .setOnAudioFocusChangeListener(focusListener, mainHandler)
            .build()
            .also { focusRequest = it }
        val result = try {
            manager.requestAudioFocus(request)
        } catch (e: Throwable) {
            Log.w(TAG, "audio focus request failed: ${e.message}")
            AudioManager.AUDIOFOCUS_REQUEST_FAILED
        }
        focusHeld = result == AudioManager.AUDIOFOCUS_REQUEST_GRANTED
        Log.i(TAG, "audio focus requested granted=$focusHeld")
        return focusHeld
    }

    private fun releaseFocus() {
        val held = focusHeld
        focusHeld = false
        val manager = audioManager ?: return
        val request = focusRequest ?: return
        if (!held) return
        runCatching { manager.abandonAudioFocusRequest(request) }
        Log.i(TAG, "audio focus released")
    }

    /// Delivered on the main thread. Focus changes never touch the socket:
    /// they pause or duck the local track, and the connection reacts to
    /// [AudioFocusEvent] for the panel and (on a permanent loss) the stream.
    private fun handleFocus(raw: Int) {
        val change = when (raw) {
            AudioManager.AUDIOFOCUS_GAIN -> FocusChange.Gain
            AudioManager.AUDIOFOCUS_LOSS -> FocusChange.Loss
            AudioManager.AUDIOFOCUS_LOSS_TRANSIENT -> FocusChange.LossTransient
            AudioManager.AUDIOFOCUS_LOSS_TRANSIENT_CAN_DUCK -> FocusChange.LossTransientCanDuck
            else -> return
        }
        // A permanent loss revokes the grant: the next start must request it
        // again, even if this player never gets a gain for it.
        if (change == FocusChange.Loss) focusHeld = false
        val audio = track
        val action = AudioFocusPolicy.decide(
            change = change,
            playing = running && audio != null,
            suspended = suspended,
            ducked = ducked,
        )
        Log.i(TAG, "audio focus change=$raw action=$action")
        when (action) {
            FocusAction.None -> Unit
            FocusAction.Pause -> {
                suspended = true
                queue.clear()
                runCatching { audio?.pause() }
                onFocus(AudioFocusEvent.Paused)
            }
            FocusAction.PauseForGood -> {
                suspended = true
                ducked = false
                queue.clear()
                runCatching { audio?.pause() }
                onFocus(AudioFocusEvent.PausedForGood)
            }
            FocusAction.Duck -> {
                ducked = true
                runCatching { audio?.setVolume(AudioFocusPolicy.DUCK_VOLUME) }
            }
            FocusAction.Resume -> {
                suspended = false
                if (ducked) {
                    ducked = false
                    runCatching { audio?.setVolume(AudioFocusPolicy.FULL_VOLUME) }
                }
                queue.clear()
                runCatching { audio?.play() }
                onFocus(AudioFocusEvent.Resumed)
            }
        }
    }

    private fun writerLoop(audio: AudioTrack) {
        while (running) {
            val chunk = try {
                queue.poll(200, TimeUnit.MILLISECONDS)
            } catch (e: InterruptedException) {
                return
            } ?: continue
            if (!running) return
            // Paused by focus: keep draining so the queue stays empty.
            if (suspended) continue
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
