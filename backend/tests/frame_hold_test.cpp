// A stream encoder that holds a picture (returns true with an empty packet)
// must not turn into an empty tile frame: encode_capture_frame reports
// `held = true` with no payload/tiles and the capture skips the publish.
#include <cstdio>
#include <string>
#include <vector>

#include "capture/av1_encoder.h"
#include "capture/frame_encode.h"
#include "protocol/frame_packet.h"

namespace {

int g_checks = 0;
int g_failures = 0;

void expect(bool ok, const char* what) {
  ++g_checks;
  if (!ok) {
    ++g_failures;
    std::fprintf(stderr, "FAIL: %s\n", what);
  }
}

/// Always reports success while producing no packet, like libvpx's dropframe
/// hold. `emit_after` lets the same fake start producing a packet later, to
/// prove the next real frame is still an av1_only stream frame.
class holding_stream_encoder final : public molink::av1_stream_encoder {
 public:
  explicit holding_stream_encoder(int emit_after)
      : emit_after_(emit_after) {}

  molink::video_codec codec() const override {
    return molink::video_codec::vp9_stream;
  }

  bool encode_stream(const uint8_t*, std::size_t, int, int, int, bool keyframe,
                     std::vector<uint8_t>& out, bool& out_keyframe,
                     std::string&) override {
    ++calls_;
    out.clear();
    out_keyframe = keyframe;
    if (emit_after_ < 0 || calls_ <= emit_after_) return true;
    out = {0x01, 0x02, 0x03, 0x04};
    return true;
  }

  int calls() const { return calls_; }

 private:
  int emit_after_ = -1;
  int calls_ = 0;
};

/// Fails like a dead stream encoder: the host must skip the frame, not fall
/// back to a tile payload while the viewer is in video mode.
class failing_stream_encoder final : public molink::av1_stream_encoder {
 public:
  molink::video_codec codec() const override {
    return molink::video_codec::vp9_stream;
  }

  bool encode_stream(const uint8_t*, std::size_t, int, int, int, bool,
                     std::vector<uint8_t>& out, bool& out_keyframe,
                     std::string& error) override {
    out.clear();
    out_keyframe = false;
    error = "fake encoder failure";
    return false;
  }
};

}  // namespace

int main() {
  constexpr int kWidth = 64;
  constexpr int kHeight = 64;
  constexpr std::size_t kStride = kWidth * 4;
  std::vector<uint8_t> pixels(kStride * kHeight, 0x80);
  for (std::size_t i = 3; i < pixels.size(); i += 4) pixels[i] = 255;

  molink::encode_options options;
  options.compress = false;
  options.format = molink::tile_format::bgra;
  options.stream_only = true;

  holding_stream_encoder encoder(/*emit_after=*/10);
  options.av1_stream = &encoder;
  options.av1_stream_keyframe = true;

  for (int frame = 0; frame < 10; ++frame) {
    molink::protocol::frame_header header;
    header.frame_seq = static_cast<uint32_t>(frame + 1);
    header.flags = molink::protocol::kFrameFlagPartial;
    header.screen_w = kWidth;
    header.screen_h = kHeight;
    header.tile_w = 64;
    header.tile_h = 64;

    std::vector<molink::protocol::tile_blob> tiles;
    molink::protocol::tile_blob tile;
    tile.x = 0;
    tile.y = 0;
    tile.w = kWidth;
    tile.h = kHeight;
    tile.data.assign(static_cast<std::size_t>(kWidth) * kHeight * 4, 0x80);
    tiles.push_back(std::move(tile));

    std::vector<uint8_t> payload;
    std::vector<uint8_t> av1_payload;
    std::string err;
    bool av1_only = true;
    bool held = false;
    const bool encoded = molink::encode_capture_frame(
        header, tiles, options, pixels.data(), kStride, payload, &av1_payload,
        err, &av1_only, &held);
    expect(!encoded, "a held stream frame is not encoded");
    expect(held, "the caller is told the picture was held");
    expect(err.empty(), "a held frame is not an error");
    expect(!av1_only, "a held frame does not claim av1_only");
    expect(payload.empty(), "no empty tile payload is built for a held frame");
    expect(av1_payload.empty(), "no stream packet is produced while held");
    expect(tiles.empty(), "the tile fallback is not emitted in stream mode");
  }
  expect(encoder.calls() == 10, "the encoder saw all ten held pictures");

  // The next frame produces a packet: it is a normal stream frame.
  {
    molink::protocol::frame_header header;
    header.frame_seq = 11;
    header.flags = molink::protocol::kFrameFlagPartial;
    header.screen_w = kWidth;
    header.screen_h = kHeight;
    header.tile_w = 64;
    header.tile_h = 64;
    std::vector<molink::protocol::tile_blob> tiles;
    std::vector<uint8_t> payload;
    std::vector<uint8_t> av1_payload;
    std::string err;
    bool av1_only = false;
    bool held = true;
    const bool encoded = molink::encode_capture_frame(
        header, tiles, options, pixels.data(), kStride, payload, &av1_payload,
        err, &av1_only, &held);
    expect(encoded, "the next frame with a packet encodes normally");
    expect(!held, "a frame with a packet is not held");
    expect(av1_only, "the emitted frame is a stream frame");
    expect(!av1_payload.empty(), "the stream payload carries the packet");
    expect(payload.empty(), "no tile payload accompanies a stream frame");
    expect(err.empty(), "the stream frame encodes without error");
  }

  // A hard encoder failure in stream mode also produces no tile fallback.
  {
    failing_stream_encoder failing;
    options.av1_stream = &failing;
    molink::protocol::frame_header header;
    header.frame_seq = 12;
    header.flags = molink::protocol::kFrameFlagPartial;
    header.screen_w = kWidth;
    header.screen_h = kHeight;
    header.tile_w = 64;
    header.tile_h = 64;
    std::vector<molink::protocol::tile_blob> tiles;
    molink::protocol::tile_blob tile;
    tile.x = 0;
    tile.y = 0;
    tile.w = kWidth;
    tile.h = kHeight;
    tile.data.assign(static_cast<std::size_t>(kWidth) * kHeight * 4, 0x80);
    tiles.push_back(std::move(tile));
    std::vector<uint8_t> payload;
    std::vector<uint8_t> av1_payload;
    std::string err;
    bool av1_only = true;
    bool held = false;
    const bool encoded = molink::encode_capture_frame(
        header, tiles, options, pixels.data(), kStride, payload, &av1_payload,
        err, &av1_only, &held);
    expect(!encoded, "a failed stream encode fails the frame");
    expect(!held, "a failure is not reported as a held picture");
    expect(!err.empty(), "the encoder error is reported");
    expect(!av1_only, "a failed stream frame is not marked av1_only");
    expect(payload.empty(), "no tile payload is built on stream failure");
    expect(tiles.empty(), "stream mode does not fall back to tiles");
  }

  // Adaptive mode (not pinned to the stream) keeps the tile fallback when the
  // stream encoder fails mid-flight, so the picture keeps updating.
  {
    failing_stream_encoder failing;
    molink::encode_options adaptive = options;
    adaptive.stream_only = false;
    adaptive.av1_stream = &failing;
    molink::protocol::frame_header header;
    header.frame_seq = 13;
    header.flags = molink::protocol::kFrameFlagPartial;
    header.screen_w = kWidth;
    header.screen_h = kHeight;
    header.tile_w = 64;
    header.tile_h = 64;
    std::vector<molink::protocol::tile_blob> tiles;
    molink::protocol::tile_blob tile;
    tile.x = 0;
    tile.y = 0;
    tile.w = kWidth;
    tile.h = kHeight;
    tile.data.assign(static_cast<std::size_t>(kWidth) * kHeight * 4, 0x80);
    tiles.push_back(std::move(tile));
    std::vector<uint8_t> payload;
    std::vector<uint8_t> av1_payload;
    std::string err;
    bool av1_only = true;
    bool held = false;
    const bool encoded = molink::encode_capture_frame(
        header, tiles, adaptive, pixels.data(), kStride, payload,
        &av1_payload, err, &av1_only, &held);
    expect(encoded, "adaptive mode still encodes the frame");
    expect(!held, "an encoder failure is not a held picture");
    expect(!av1_only, "the tile fallback is not a stream frame");
    expect(!payload.empty(), "adaptive mode falls back to a tile payload");
  }

  // Stream-only mode without any encoder: no tile frame is built at all.
  {
    molink::encode_options no_encoder = options;
    no_encoder.stream_only = true;
    no_encoder.av1_stream = nullptr;
    molink::protocol::frame_header header;
    header.frame_seq = 14;
    header.flags = molink::protocol::kFrameFlagKeyframe;
    header.screen_w = kWidth;
    header.screen_h = kHeight;
    header.tile_w = 64;
    header.tile_h = 64;
    std::vector<molink::protocol::tile_blob> tiles;
    molink::protocol::tile_blob tile;
    tile.x = 0;
    tile.y = 0;
    tile.w = kWidth;
    tile.h = kHeight;
    tile.data.assign(static_cast<std::size_t>(kWidth) * kHeight * 4, 0x80);
    tiles.push_back(std::move(tile));
    std::vector<uint8_t> payload;
    std::vector<uint8_t> av1_payload;
    std::string err;
    bool av1_only = true;
    bool held = false;
    const bool encoded = molink::encode_capture_frame(
        header, tiles, no_encoder, pixels.data(), kStride, payload,
        &av1_payload, err, &av1_only, &held);
    expect(!encoded, "stream-only mode without an encoder encodes nothing");
    expect(payload.empty(), "no tile payload is built without a stream encoder");
    expect(!av1_only, "an encoder-less frame is not a stream picture");
    expect(!held, "an encoder-less frame is not reported as held");
  }

  std::printf("%d checks, %d failures\n", g_checks, g_failures);
  return g_failures == 0 ? 0 : 1;
}
