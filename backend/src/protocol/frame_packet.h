/**
 * @file frame_packet.h
 * @brief moLink wire protocol: the "MOLK" packet and its FRAME payload.
 *
 * This header is the single source of truth for the bytes that cross a
 * transport. Both transports — custom UDP between desktop cores and WebRTC
 * RTCDataChannel between a browser and a core — carry exactly these bytes.
 * Nothing here may depend on libuvcpp, so the codec can be reused by a future
 * UDP path, a test harness, or a second implementation in another language.
 *
 * The "MOLK" magic is a protocol contract (see docs/dev.md §0) and must never
 * change. kProtocolVersion may be bumped for layout changes; every field is
 * little-endian regardless of host byte order.
 *
 * Packet header (32 bytes):
 *
 *   offset  size  field
 *   0       4     magic       "MOLK"
 *   4       1     version     kProtocolVersion
 *   5       1     type        packet_type
 *   6       2     flags       packet_flags
 *   8       4     session     session id assigned by the core
 *   12      4     seq         packet sequence within the session
 *   16      8     ts_us       capture timestamp, microseconds since Unix epoch
 *   24      4     payload_len length of the payload that follows
 *   28      4     reserved    zero
 *
 * FRAME payload (16-byte body header followed by N tile entries and tile bytes):
 *
 *   offset  size  field
 *   0       4     frame_seq
 *   4       2     tile_count
 *   6       1     codec       codec enum
 *   7       1     flags       frame_flags
 *   8       2     screen_w
 *   10      2     screen_h
 *   12      2     tile_w      nominal tile grid width
 *   14      2     tile_h      nominal tile grid height
 *
 *   then tile_count entries of 16 bytes:
 *   0       2     x
 *   2       2     y
 *   4       2     w
 *   6       2     h
 *   8       1     flags       tile_flags
 *   9       3     reserved    zero
 *   12      4     byte_length
 *
 *   then the tile payloads, concatenated in entry order. Each tile's bytes are
 *   codec-specific: raw BGRA rows for codec::bgra, an encoded bitstream for
 *   codec::h264 / codec::av1. A tile's encoded bytes never span two packets.
 */
#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace molink {
namespace protocol {

inline constexpr char kMagic[4] = {'M', 'O', 'L', 'K'};
inline constexpr std::size_t kPacketHeaderSize = 32;
inline constexpr std::size_t kFrameHeaderSize = 16;
inline constexpr std::size_t kTileEntrySize = 16;
inline constexpr uint8_t kProtocolVersion = 1;

/// Upper bound for one packet payload. Keeps a malformed or hostile length
/// field from asking the receiver to allocate the world. A 4K BGRA keyframe is
/// about 33 MiB, so this must stay above that.
inline constexpr uint32_t kMaxPayloadBytes = 64u * 1024u * 1024u;
inline constexpr uint16_t kMaxTilesPerFrame = 4096;

enum class packet_type : uint8_t {
  hello = 0x01,      ///< JSON control payload (transport-level hello)
  frame = 0x02,      ///< FRAME payload, see build_frame_payload()
  ack = 0x03,        ///< JSON control payload
  input = 0x10,      ///< JSON input event batch (pointer/key)
  clipboard = 0x11,  ///< JSON clipboard payload
  /// File transfer bytes: u32 transfer id, u32 reserved, u64 offset, data.
  file_data = 0x12,
  /// Raw interleaved PCM for the format advertised in the welcome message.
  audio = 0x13,
  /// Voice-call PCM: 48 kHz mono little-endian 16-bit, both directions.
  voice = 0x14,
  /// Per-cell freshness map: u16 cols, u16 rows, u16 cell, u16 reserved,
  /// then cols*rows u64 capture timestamps (microseconds, little-endian).
  /// Lets a client find tiles whose newest pixels it never received.
  tile_clock = 0x15,
  /// Per-cell applied-sequence map: u16 cols, u16 rows, u16 cell, u16
  /// reserved, then cols*rows u32 capture sequences (little-endian). A client
  /// that advertised `seq_clock` in hello receives one with every frame
  /// response: comparing it with what it applied names the exact cells it
  /// missed, so a lost frame is repaired on the next response instead of after
  /// the one-second timestamp window.
  tile_seq = 0x16,
  /// Clipboard virtual-file range reply (client -> host): u32 request id,
  /// u32 error code, u64 offset, then the bytes of that range. Answers a
  /// JSON `{"type":"file","action":"fetch"}`. 0x15 is already tile_clock, so
  /// this is the next free control-band value rather than the number an
  /// early draft of the feature mentioned.
  clipboard_range = 0x17,
  /// Clipboard file range reply (host -> client): u32 file id, u32 status
  /// (0 = ok, 1 = read error, 2 = the clipboard changed / file is gone),
  /// u64 offset, then the bytes of that range. Answers a JSON
  /// `{"type":"file","action":"clipboard-pull"}`. 0x16 belongs to tile_seq and
  /// 0x17 to the reverse direction, so this takes the next free value.
  clipboard_file = 0x18,
  /// TCP port-forward bytes: u16 stream id (network order), then raw bytes.
  /// The matching `forward-open` / `forward-close` control messages travel as
  /// JSON text with the same stream id.
  forward_data = 0x19,
  /// Terminal bytes on the session connection: the same body `/ws/terminal`
  /// used — u8 kind (1 = output, 2 = input), u64 terminal id, and for output a
  /// u64 sequence number, then the raw bytes. See protocol/terminal_frame.h.
  /// The four `term-*` control messages travel as JSON text on this socket.
  terminal_data = 0x1a,
  control = 0x7f,    ///< JSON control payload, session-scoped
  ping = 0x80,       ///< empty payload
  pong = 0x81,       ///< empty payload
};

/// The traffic class a serialized packet belongs to. Transports use it to map
/// callers that still take the untyped send path onto a logical channel.
enum class packet_stream : uint8_t {
  control,
  video,
  audio,
  file,
};

enum packet_flags : uint16_t {
  kPacketFlagKeyframe = 1u << 0,
  kPacketFlagCompressed = 1u << 1,
  kPacketFlagLast = 1u << 2,
  /// A patch frame produced in answer to `request-tiles`: its tiles replace
  /// the named screen rectangles and do not continue the delta chain.
  kPacketFlagTileRefresh = 1u << 3,
  /// First audio packet after a gate-muted stretch (or a quality change):
  /// the viewer resets its jitter buffer instead of treating the gap as lost
  /// audio. The payload is ordinary PCM in the advertised format.
  kPacketFlagAudioResume = 1u << 4,
};

enum class codec : uint8_t {
  bgra = 1,            ///< raw 32-bit BGRA tiles, top-down
  png = 2,             ///< PNG-encoded tile
  h264 = 3,            ///< H.264 Annex-B tile
  av1 = 4,             ///< AV1 OBU tile
  deflate_bgra = 5,    ///< zlib deflate of a raw BGRA tile
  rgb24 = 6,           ///< packed 24-bit RGB (R,G,B), alpha dropped
  rgb565 = 7,          ///< packed 16-bit RGB565, little-endian
  deflate_rgb24 = 8,   ///< zlib deflate of an rgb24 tile
  deflate_rgb565 = 9,  ///< zlib deflate of an rgb565 tile
  gray8 = 10,          ///< one 8-bit luminance byte per pixel
  deflate_gray8 = 11,  ///< zlib deflate of a gray8 tile
  /// A frame of a low-delay AV1 stream: one full-screen picture that is only
  /// decodable once the stream's keyframe has been seen. Receivers that did
  /// not advertise the capability never see this codec.
  av1_stream = 12,
  /// A baseline JPEG tile. Full-screen stream frames use it on the way to the
  /// page: the browser decodes it natively, which is far cheaper than zlib and
  /// much smaller than raw pixels.
  jpeg = 13,
  /// A frame of a low-delay H.264 stream, in Annex-B (the SPS/PPS ride the
  /// keyframe). Distinct from @ref h264, which is a self-contained tile: a
  /// stream frame only decodes on top of the previous one, and the browser
  /// decodes it through WebCodecs. This is the codec a viewer falls back to
  /// when it cannot decode AV1.
  h264_stream = 14,
  /// Low-delay VP8 and VP9 streams (libvpx on the host, WebCodecs in the
  /// page). Raw codec frames: no SPS/PPS description, no Annex-B framing.
  vp8_stream = 15,
  vp9_stream = 16,
};

enum frame_flags : uint8_t {
  kFrameFlagKeyframe = 1u << 0,
  kFrameFlagPartial = 1u << 1,  ///< only changed tiles are present
  /// The tile bodies are zlib streams. Redundant with the deflate_* codec
  /// values (which older clients already decode), and kept as an explicit
  /// `encoding=deflate` bit for diagnostics: the frame header and the tile
  /// table themselves are never compressed, only the bytes after them.
  kFrameFlagDeflated = 1u << 2,
};

enum tile_flags : uint8_t {
  kTileFlagChanged = 1u << 0,
  kTileFlagKeyframe = 1u << 1,
};

/// True when @p value is one of the deflate_* codecs: every tile's
/// `byte_length` is a zlib stream rather than raw pixels.
inline bool codec_is_deflated(uint8_t value) {
  switch (static_cast<codec>(value)) {
    case codec::deflate_bgra:
    case codec::deflate_rgb24:
    case codec::deflate_rgb565:
    case codec::deflate_gray8:
      return true;
    default:
      return false;
  }
}

/// True when the codec is one of the stateful low-delay stream codecs. A
/// stream frame references the previous picture; the send clock must never
/// apply tile backpressure to it.
inline bool codec_is_stream(uint8_t value) {
  switch (static_cast<codec>(value)) {
    case codec::av1_stream:
    case codec::h264_stream:
    case codec::vp8_stream:
    case codec::vp9_stream:
      return true;
    default:
      return false;
  }
}

/// The deflate codec that carries the same pixels as a raw pixel codec, or
/// false when @p value is not a raw pixel codec (already deflated, a stream
/// frame, JPEG, ...). The send path only deflates raw pixel tiles; anything
/// else is left exactly as the capture produced it.
inline bool deflate_variant_of(uint8_t value, uint8_t& out) {
  switch (static_cast<codec>(value)) {
    case codec::bgra:
      out = static_cast<uint8_t>(codec::deflate_bgra);
      return true;
    case codec::rgb24:
      out = static_cast<uint8_t>(codec::deflate_rgb24);
      return true;
    case codec::rgb565:
      out = static_cast<uint8_t>(codec::deflate_rgb565);
      return true;
    case codec::gray8:
      out = static_cast<uint8_t>(codec::deflate_gray8);
      return true;
    default:
      return false;
  }
}

struct packet {
  uint8_t version = kProtocolVersion;
  uint8_t type = 0;  ///< packet_type
  uint16_t flags = 0;
  uint32_t session = 0;
  uint32_t seq = 0;
  uint64_t ts_us = 0;
  std::vector<uint8_t> payload;
};

/// Serialize one packet. Returns false and fills @p err on invalid input.
bool encode_packet(const packet& p, std::vector<uint8_t>& out, std::string& err);

/// Serialize a packet without first copying the payload into a packet object.
/// Used on the frame hot path, where the payload is already a contiguous
/// buffer produced by the capture thread.
bool encode_packet_into(std::vector<uint8_t>& out, uint8_t type, uint16_t flags,
                        uint32_t session, uint32_t seq, uint64_t ts_us,
                        const uint8_t* payload, std::size_t payload_len,
                        std::string& err);

/// Parse exactly one packet from [data, data + len). The buffer must contain
/// one whole packet and nothing after it. Returns false and fills @p err on
/// bad magic, unsupported version, or a payload length that does not match.
bool decode_packet(const uint8_t* data, std::size_t len, packet& out,
                   std::string& err);

/// True when [data, data + len) starts with a whole MOLK packet header.
bool has_packet_header(const uint8_t* data, std::size_t len);

/// Classify a serialized packet by its header type byte, without decoding the
/// payload. Anything that does not start with a MOLK header — and every type
/// that is not media — is control: the untyped send path predates the channel
/// split and most of what rides it is small JSON traffic.
packet_stream packet_stream_of(const uint8_t* data, std::size_t len);

/// True when the packet is a frame that starts a decodable chain. Checks both
/// the packet flag and the frame header, because producers set one or both.
bool packet_is_keyframe(const uint8_t* data, std::size_t len);

/// True when a FRAME *payload* (without the MOLK packet header) marks itself a
/// keyframe in its own frame header. The receiver decodes this bit; the
/// packet-level flag is a scheduler hint and, for the tile path, is computed
/// from whether every tile is present. A sender that decides whether a viewer
/// can decode a payload must use this header bit, not a separately tracked
/// tile keyframe.
bool frame_payload_is_keyframe(const uint8_t* data, std::size_t len);

struct frame_header {
  uint32_t frame_seq = 0;
  uint16_t tile_count = 0;
  uint8_t codec = 0;  ///< codec
  uint8_t flags = 0;  ///< frame_flags
  uint16_t screen_w = 0;
  uint16_t screen_h = 0;
  uint16_t tile_w = 0;
  uint16_t tile_h = 0;
};

struct tile_blob {
  uint16_t x = 0;
  uint16_t y = 0;
  uint16_t w = 0;
  uint16_t h = 0;
  uint8_t flags = 0;  ///< tile_flags
  std::vector<uint8_t> data;
};

/// Build a FRAME payload from tiles. Fills in tile_count on the copy of the
/// header that goes on the wire; @p h itself is not modified. Tile data larger
/// than kMaxPayloadBytes is rejected.
bool build_frame_payload(const frame_header& h,
                         const std::vector<tile_blob>& tiles,
                         std::vector<uint8_t>& out, std::string& err);

struct tile_view {
  uint16_t x = 0;
  uint16_t y = 0;
  uint16_t w = 0;
  uint16_t h = 0;
  uint8_t flags = 0;
  const uint8_t* data = nullptr;
  std::size_t size = 0;
};

struct parsed_frame {
  frame_header header;
  std::vector<tile_view> tiles;
};

/// Parse a FRAME payload. Tile views point into @p data and stay valid as long
/// as the caller owns that buffer.
bool parse_frame_payload(const uint8_t* data, std::size_t len,
                         parsed_frame& out, std::string& err);

}  // namespace protocol
}  // namespace molink
