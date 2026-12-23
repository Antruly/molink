package com.molink.app.net

import java.nio.ByteBuffer
import java.nio.ByteOrder

/// Kotlin mirror of `backend/src/protocol/frame_packet.h`, matching the
/// TypeScript copy in `frontend/src/lib/protocol.ts`. All integers are
/// little-endian; the byte layout is a contract with the core.
object Molk {
    const val PACKET_HEADER_BYTES = 32
    const val FRAME_HEADER_BYTES = 16
    const val TILE_ENTRY_BYTES = 16
    const val MAX_PAYLOAD_BYTES = 64 * 1024 * 1024
    const val PROTOCOL_VERSION = 1

    const val TYPE_HELLO = 0x01
    const val TYPE_FRAME = 0x02
    const val TYPE_ACK = 0x03
    /// File bytes: u32 transfer id, u32 reserved, u64 offset, then the bytes.
    const val TYPE_FILE_DATA = 0x12
    /// Interleaved 16-bit little-endian PCM, one packet per host chunk. The
    /// format comes from `welcome.audio_format` / the `audio started` reply.
    const val TYPE_AUDIO = 0x13
    /// Per-cell freshness map: u16 cols, u16 rows, u16 cell (128), u16
    /// reserved, then cols*rows little-endian u64 capture timestamps (epoch
    /// microseconds). Used to repair tiles whose newer pixels never arrived.
    const val TYPE_TILE_CLOCK = 0x15
    /// One `clipboard-pull` answer: u32 file id, u32 status, u64 offset, then
    /// the bytes of that range (host to client, protocol 4.9).
    const val TYPE_CLIPBOARD_FILE = 0x18

    /// The host's silence gate just reopened (or its audio format changed):
    /// this packet starts a fresh chain, so a stale backlog must be dropped.
    const val PACKET_FLAG_AUDIO_RESUME = 1 shl 4

    const val CODEC_BGRA = 1
    const val CODEC_H264 = 3
    const val CODEC_AV1 = 4
    const val CODEC_DEFLATE_BGRA = 5
    const val CODEC_RGB24 = 6
    const val CODEC_RGB565 = 7
    const val CODEC_DEFLATE_RGB24 = 8
    const val CODEC_DEFLATE_RGB565 = 9
    const val CODEC_GRAY8 = 10
    const val CODEC_DEFLATE_GRAY8 = 11
    /// Whole-screen low-delay streams: one access unit per frame packet.
    /// AV1 is 12 because the host's packet definition predates the stream
    /// block; the other streams follow in their original order.
    const val CODEC_AV1_STREAM = 12
    const val CODEC_H264_STREAM = 14
    const val CODEC_VP8_STREAM = 15
    const val CODEC_VP9_STREAM = 16

    const val FRAME_FLAG_KEYFRAME = 1
    const val FRAME_FLAG_PARTIAL = 1 shl 1
    const val FRAME_FLAG_DEFLATED = 1 shl 2

    const val TILE_FLAG_CHANGED = 1
    const val TILE_FLAG_KEYFRAME = 1 shl 1

    const val BUTTON_LEFT = 1
    const val BUTTON_MIDDLE = 2
    const val BUTTON_RIGHT = 3

    /// Raw pixel layout of a tile codec, or null when the codec is a whole
    /// picture stream (H.264/VP9/JPEG) that the tile path cannot paint.
    fun pixelLayout(codec: Int): PixelLayout? = when (codec) {
        CODEC_BGRA, CODEC_DEFLATE_BGRA -> PixelLayout.BGRA
        CODEC_RGB24, CODEC_DEFLATE_RGB24 -> PixelLayout.RGB24
        CODEC_RGB565, CODEC_DEFLATE_RGB565 -> PixelLayout.RGB565
        CODEC_GRAY8, CODEC_DEFLATE_GRAY8 -> PixelLayout.GRAY8
        else -> null
    }

    fun isDeflated(codec: Int): Boolean = when (codec) {
        CODEC_DEFLATE_BGRA, CODEC_DEFLATE_RGB24,
        CODEC_DEFLATE_RGB565, CODEC_DEFLATE_GRAY8 -> true
        else -> false
    }

    /// True for the per-viewer video streams: the tile table carries one
    /// access unit encoded by the host's VP9/H.264 encoder, not pixels.
    fun isStreamCodec(codec: Int): Boolean =
        codec == CODEC_AV1_STREAM || codec == CODEC_H264_STREAM ||
            codec == CODEC_VP8_STREAM || codec == CODEC_VP9_STREAM

    fun codecName(codec: Int): String = when (codec) {
        CODEC_BGRA -> "bgra"
        CODEC_DEFLATE_BGRA -> "deflate-bgra"
        CODEC_RGB24 -> "rgb24"
        CODEC_RGB565 -> "rgb565"
        CODEC_GRAY8 -> "gray8"
        CODEC_H264 -> "h264"
        CODEC_AV1 -> "av1"
        CODEC_AV1_STREAM -> "av1-stream"
        CODEC_H264_STREAM -> "h264-stream"
        CODEC_VP8_STREAM -> "vp8-stream"
        CODEC_VP9_STREAM -> "vp9-stream"
        else -> "codec-$codec"
    }

    fun bytesPerPixel(layout: PixelLayout): Int = when (layout) {
        PixelLayout.BGRA -> 4
        PixelLayout.RGB24 -> 3
        PixelLayout.RGB565 -> 2
        PixelLayout.GRAY8 -> 1
    }
}

enum class PixelLayout { BGRA, RGB24, RGB565, GRAY8 }

class ProtocolException(message: String) : Exception(message)

data class MolkPacket(
    val type: Int,
    val flags: Int,
    val session: Long,
    val seq: Long,
    val tsUs: Long,
    val payload: ByteArray,
)

data class TileData(
    val x: Int,
    val y: Int,
    val w: Int,
    val h: Int,
    val flags: Int,
    val data: ByteArray,
)

data class ScreenFrame(
    val frameSeq: Long,
    val codec: Int,
    val flags: Int,
    val width: Int,
    val height: Int,
    val tileWidth: Int,
    val tileHeight: Int,
    val tiles: List<TileData>,
) {
    val keyframe: Boolean get() = (flags and Molk.FRAME_FLAG_KEYFRAME) != 0
    val deflated: Boolean get() = (flags and Molk.FRAME_FLAG_DEFLATED) != 0
}

/// Parses the 32-byte MOLK packet header. `length` is the number of valid
/// bytes in @p bytes (a WebSocket frame buffer may be larger than the frame).
fun decodePacket(bytes: ByteArray, length: Int = bytes.size): MolkPacket {
    if (length < Molk.PACKET_HEADER_BYTES) throw ProtocolException("truncated packet header")
    if (bytes[0] != 0x4d.toByte() || bytes[1] != 0x4f.toByte() ||
        bytes[2] != 0x4c.toByte() || bytes[3] != 0x4b.toByte()
    ) {
        throw ProtocolException("bad magic (expected MOLK)")
    }
    val view = ByteBuffer.wrap(bytes, 0, length).order(ByteOrder.LITTLE_ENDIAN)
    val version = bytes[4].toInt() and 0xff
    if (version != Molk.PROTOCOL_VERSION) {
        throw ProtocolException("unsupported protocol version $version")
    }
    val payloadLen = view.getInt(24)
    if (payloadLen < 0 || payloadLen > Molk.MAX_PAYLOAD_BYTES) {
        throw ProtocolException("payload length out of range")
    }
    if (payloadLen != length - Molk.PACKET_HEADER_BYTES) {
        throw ProtocolException("payload length mismatch")
    }
    val payload = ByteArray(payloadLen)
    System.arraycopy(bytes, Molk.PACKET_HEADER_BYTES, payload, 0, payloadLen)
    return MolkPacket(
        type = bytes[5].toInt() and 0xff,
        flags = view.getShort(6).toInt() and 0xffff,
        session = view.getInt(8).toLong() and 0xffffffffL,
        seq = view.getInt(12).toLong() and 0xffffffffL,
        tsUs = view.getLong(16),
        payload = payload,
    )
}

/// Parses a frame payload: 16-byte header, a tile table, then the tile bodies.
/// Bounds are checked exactly like the web client so a truncated or
/// over-long frame is rejected whole instead of painting garbage.
fun parseFrame(payload: ByteArray): ScreenFrame {
    if (payload.size < Molk.FRAME_HEADER_BYTES) throw ProtocolException("truncated frame header")
    val view = ByteBuffer.wrap(payload).order(ByteOrder.LITTLE_ENDIAN)
    val frameSeq = view.getInt(0).toLong() and 0xffffffffL
    val tileCount = view.getShort(4).toInt() and 0xffff
    val codec = payload[6].toInt() and 0xff
    val flags = payload[7].toInt() and 0xff
    val screenW = view.getShort(8).toInt() and 0xffff
    val screenH = view.getShort(10).toInt() and 0xffff
    val tileW = view.getShort(12).toInt() and 0xffff
    val tileH = view.getShort(14).toInt() and 0xffff

    val tableEnd = Molk.FRAME_HEADER_BYTES + tileCount * Molk.TILE_ENTRY_BYTES
    if (tableEnd > payload.size) throw ProtocolException("truncated tile table")

    val tiles = ArrayList<TileData>(tileCount)
    var offset = tableEnd
    for (i in 0 until tileCount) {
        val entry = Molk.FRAME_HEADER_BYTES + i * Molk.TILE_ENTRY_BYTES
        val size = view.getInt(entry + 12)
        if (size < 0 || size > payload.size - offset) {
            throw ProtocolException("tile $i overruns frame payload")
        }
        val data = ByteArray(size)
        System.arraycopy(payload, offset, data, 0, size)
        tiles.add(
            TileData(
                x = view.getShort(entry).toInt() and 0xffff,
                y = view.getShort(entry + 2).toInt() and 0xffff,
                w = view.getShort(entry + 4).toInt() and 0xffff,
                h = view.getShort(entry + 6).toInt() and 0xffff,
                flags = payload[entry + 8].toInt() and 0xff,
                data = data,
            )
        )
        offset += size
    }
    if (offset != payload.size) throw ProtocolException("frame payload has trailing bytes")

    return ScreenFrame(
        frameSeq = frameSeq,
        codec = codec,
        flags = flags,
        width = screenW,
        height = screenH,
        tileWidth = tileW,
        tileHeight = tileH,
        tiles = tiles,
    )
}
