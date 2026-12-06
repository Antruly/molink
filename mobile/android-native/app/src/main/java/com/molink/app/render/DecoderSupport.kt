package com.molink.app.render

import android.media.MediaCodecList
import android.media.MediaFormat

/// What this phone can decode, asked before the `hello`.
///
/// The host only sends a stream codec to a viewer that advertised it, and it
/// picks the primary codec from what every watching viewer can take. Claiming
/// AV1 on a phone without an AV1 decoder would therefore hand this viewer a
/// picture it cannot paint; asking the platform first keeps the promise true.
object DecoderSupport {

    /// True when the platform lists an AV1 decoder (hardware on most recent
    /// phones, a software decoder on older ones and on the emulator).
    val av1: Boolean by lazy { hasDecoder(MediaFormat.MIMETYPE_VIDEO_AV1) }

    /// The rule for the `hello` flag: AV1 is only advertised when the user
    /// kept video decode on *and* the device can decode it.
    fun advertisesAv1(streamEnabled: Boolean, decoderPresent: Boolean): Boolean =
        streamEnabled && decoderPresent

    private fun hasDecoder(mime: String): Boolean = runCatching {
        MediaCodecList(MediaCodecList.REGULAR_CODECS).codecInfos.any { info ->
            !info.isEncoder && info.supportedTypes.any { it.equals(mime, ignoreCase = true) }
        }
    }.getOrDefault(false)
}
