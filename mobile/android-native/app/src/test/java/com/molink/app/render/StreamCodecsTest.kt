package com.molink.app.render

import com.molink.app.net.Molk
import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertNull
import org.junit.Assert.assertTrue
import org.junit.Test

/// AV1 is the fourth per-viewer stream codec. These are the wire facts the
/// decoder and the `hello` depend on: the packet code, the routing decision,
/// the status label, and when the capability may be claimed.
class StreamCodecsTest {

    @Test
    fun av1StreamFramesTakeTheDecoderPath() {
        assertTrue(Molk.isStreamCodec(Molk.CODEC_AV1_STREAM))
        assertEquals("av1-stream", Molk.codecName(Molk.CODEC_AV1_STREAM))
        // A stream access unit is not a tile: the canvas must not try to paint
        // it as pixels.
        assertNull(Molk.pixelLayout(Molk.CODEC_AV1_STREAM))
    }

    @Test
    fun av1TileCodecIsNotAStream() {
        // Codec 4 is a still AV1 tile; it must not be routed to the stream
        // decoder.
        assertFalse(Molk.isStreamCodec(Molk.CODEC_AV1))
    }

    @Test
    fun av1IsAdvertisedOnlyWhenTheDeviceCanDecodeIt() {
        assertTrue(DecoderSupport.advertisesAv1(streamEnabled = true, decoderPresent = true))
        assertFalse(DecoderSupport.advertisesAv1(streamEnabled = false, decoderPresent = true))
        assertFalse(DecoderSupport.advertisesAv1(streamEnabled = true, decoderPresent = false))
    }
}
