// Send-thread tile deflate (issue #177): round trip, raw fallback and the
// capability/opt-out gate. Pure code -- no transport, no capture thread.
//
// Run with ctest (name: tile_deflate). Exits 77 when the build has no zlib.

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

#if MOLINK_HAVE_ZLIB
#include <zlib.h>
#endif

#include "compression.h"
#include "protocol/frame_packet.h"
#include "transport/tile_deflate.h"

namespace protocol = molink::protocol;

namespace {

int g_checks = 0;
int g_failures = 0;

void expect(bool condition, const char* what) {
  ++g_checks;
  if (!condition) {
    ++g_failures;
    std::fprintf(stderr, "FAIL: %s\n", what);
  }
}

/// Small deterministic PRNG so a failing seed is reproducible.
struct lcg {
  uint32_t state = 0x12345678u;
  uint8_t next() {
    state = state * 1664525u + 1013904223u;
    return static_cast<uint8_t>(state >> 24);
  }
};

protocol::tile_blob make_tile(uint16_t x, uint16_t y, uint16_t w, uint16_t h,
                              int kind, lcg& rng) {
  protocol::tile_blob tile;
  tile.x = x;
  tile.y = y;
  tile.w = w;
  tile.h = h;
  tile.flags = protocol::kTileFlagChanged;
  const std::size_t pixels = static_cast<std::size_t>(w) * h;
  if (kind == 0) {
    // Random noise: zlib cannot save 10%, so the frame must stay raw.
    tile.data.resize(pixels * 4);
    for (uint8_t& byte : tile.data) byte = rng.next();
    return tile;
  }
  // Desktop-like content: a flat window background with solid 16x16 blocks
  // and long repeated runs, like a real UI (a per-pixel gradient is *not*
  // representative -- zlib only gets ~2.4:1 on it). Highly compressible.
  tile.data.resize(pixels * 4);
  uint8_t* p = tile.data.data();
  for (uint16_t row = 0; row < h; ++row) {
    for (uint16_t col = 0; col < w; ++col) {
      const bool block = ((col / 16 + row / 16) % 5) == 0;
      const bool glyph = (row % 16) >= 4 && (row % 16) <= 11 &&
                         (col % 16) >= 6 && (col % 16) <= 9;
      p[0] = block || glyph ? 32 : 240;
      p[1] = block || glyph ? 32 : 240;
      p[2] = block || glyph ? 32 : 243;
      p[3] = 255;
      p += 4;
    }
  }
  return tile;
}

std::vector<uint8_t> make_payload(int kind, uint32_t seed, uint16_t width,
                                  uint16_t height, uint16_t tile_edge) {
  lcg rng;
  rng.state = seed;
  protocol::frame_header header;
  header.frame_seq = 7;
  header.codec = static_cast<uint8_t>(protocol::codec::bgra);
  header.flags = protocol::kFrameFlagPartial;
  header.screen_w = width;
  header.screen_h = height;
  header.tile_w = tile_edge;
  header.tile_h = tile_edge;
  std::vector<protocol::tile_blob> tiles;
  for (uint16_t ty = 0; ty < height; ty += tile_edge) {
    for (uint16_t tx = 0; tx < width; tx += tile_edge) {
      tiles.push_back(make_tile(
          tx, ty,
          static_cast<uint16_t>(std::min<int>(tile_edge, width - tx)),
          static_cast<uint16_t>(std::min<int>(tile_edge, height - ty)), kind,
          rng));
    }
  }
  std::vector<uint8_t> payload;
  std::string err;
  if (!protocol::build_frame_payload(header, tiles, payload, err)) {
    std::fprintf(stderr, "could not build test frame: %s\n", err.c_str());
  }
  return payload;
}

#if MOLINK_HAVE_ZLIB
bool inflate(const uint8_t* data, std::size_t len, std::vector<uint8_t>& out,
             std::size_t expected) {
  out.resize(expected);
  uLongf produced = static_cast<uLongf>(expected);
  const int rc = uncompress(out.data(), &produced, data,
                            static_cast<uLong>(len));
  if (rc != Z_OK || produced != expected) return false;
  out.resize(produced);
  return true;
}
#endif

void test_compressible_round_trip() {
  molink::deflate_encoder encoder(1);
  const std::vector<uint8_t> payload =
      make_payload(/*kind=*/1, 42, 640, 360, 128);
  std::vector<uint8_t> compressed;
  molink::tile_deflate_stats stats;
  std::string err;
  const bool ok = molink::deflate_tile_frame(payload, true, true, encoder,
                                             compressed, stats, err);
  expect(ok, "a desktop-like frame is compressed");
  expect(stats.compressed, "stats report compression");
  expect(stats.raw_bytes == payload.size(), "stats.raw_bytes is the input");
  expect(stats.wire_bytes == compressed.size(),
         "stats.wire_bytes is the output");
  expect(compressed.size() * 5 < payload.size(),
         "desktop content compresses at least 5:1");
  expect(stats.tiles == 15, "the 640x360/128 frame has 15 tiles");

  protocol::parsed_frame out;
  std::string parse_error;
  expect(protocol::parse_frame_payload(compressed.data(), compressed.size(),
                                       out, parse_error),
         "the compressed frame still parses");
  expect(out.header.codec ==
             static_cast<uint8_t>(protocol::codec::deflate_bgra),
         "the frame codec names the deflate encoding");
  expect((out.header.flags & protocol::kFrameFlagDeflated) != 0,
         "the frame header sets the deflated flag");
  expect(out.header.frame_seq == 7 && out.header.screen_w == 640,
         "the frame header is copied, not compressed");

  protocol::parsed_frame original;
  expect(protocol::parse_frame_payload(payload.data(), payload.size(),
                                       original, parse_error),
         "the raw frame parses");
  expect(out.tiles.size() == original.tiles.size(),
         "compression keeps the tile count");
#if MOLINK_HAVE_ZLIB
  for (std::size_t i = 0; i < out.tiles.size(); ++i) {
    std::vector<uint8_t> inflated;
    const std::size_t expected =
        static_cast<std::size_t>(out.tiles[i].w) * out.tiles[i].h * 4;
    expect(inflate(out.tiles[i].data, out.tiles[i].size, inflated, expected),
           "every tile inflates to w*h*4");
    expect(inflated.size() == original.tiles[i].size &&
               std::memcmp(inflated.data(), original.tiles[i].data,
                           inflated.size()) == 0,
           "inflated tile bytes match the source pixels");
    expect(out.tiles[i].x == original.tiles[i].x &&
               out.tiles[i].y == original.tiles[i].y,
           "tile geometry is unchanged");
  }
#endif
}

void test_incompressible_falls_back_to_raw() {
  molink::deflate_encoder encoder(1);
  const std::vector<uint8_t> payload =
      make_payload(/*kind=*/0, 99, 320, 180, 64);  // random noise
  std::vector<uint8_t> compressed;
  molink::tile_deflate_stats stats;
  std::string err;
  const bool ok = molink::deflate_tile_frame(payload, true, true, encoder,
                                             compressed, stats, err);
  expect(!ok, "random noise is not sent deflated");
  expect(compressed.empty(), "the raw fallback leaves the output empty");
  expect(stats.raw_bytes == payload.size() &&
             stats.wire_bytes == payload.size(),
         "raw stats count the original payload twice");
}

void test_capability_gate() {
  const std::vector<uint8_t> payload =
      make_payload(/*kind=*/1, 7, 320, 180, 64);
  molink::deflate_encoder encoder(1);
  std::vector<uint8_t> out;
  molink::tile_deflate_stats stats;
  std::string err;
  expect(!molink::deflate_tile_frame(payload, /*negotiated=*/false,
                                     /*enabled=*/true, encoder, out, stats,
                                     err),
         "a viewer that did not advertise tile_deflate gets raw frames");
  expect(!molink::deflate_tile_frame(payload, /*negotiated=*/true,
                                     /*enabled=*/false, encoder, out, stats,
                                     err),
         "--no-compress / the raw preset disables send-side deflate too");
  expect(out.empty(), "a refused compression writes nothing");
}

void test_already_deflated_is_left_alone() {
  molink::deflate_encoder encoder(1);
  const std::vector<uint8_t> payload =
      make_payload(/*kind=*/1, 11, 320, 180, 64);
  std::vector<uint8_t> compressed;
  molink::tile_deflate_stats stats;
  std::string err;
  expect(molink::deflate_tile_frame(payload, true, true, encoder, compressed,
                                    stats, err),
         "the first pass compresses");
  std::vector<uint8_t> again;
  expect(!molink::deflate_tile_frame(compressed, true, true, encoder, again,
                                     stats, err),
         "an already-deflated capture payload is not compressed twice");
}

void test_encoder_reuse() {
  molink::deflate_encoder encoder(1);
  const std::vector<uint8_t> payload =
      make_payload(/*kind=*/1, 123, 640, 360, 128);
  std::vector<uint8_t> first;
  std::vector<uint8_t> second;
  molink::tile_deflate_stats stats;
  std::string err;
  expect(molink::deflate_tile_frame(payload, true, true, encoder, first, stats,
                                    err),
         "first frame compresses");
  expect(molink::deflate_tile_frame(payload, true, true, encoder, second,
                                    stats, err),
         "second frame compresses with the same stream");
  expect(first == second, "the reused z_stream produces identical bytes");
}

}  // namespace

int main() {
  if (!molink::compression_available()) {
    std::printf("SKIP: built without zlib\n");
    return 77;
  }
  // zlib output depends on its compile-time defaults, so keep the ratio-only
  // assertions in mind: no expected byte strings are hard-coded here.
  test_compressible_round_trip();
  test_incompressible_falls_back_to_raw();
  test_capability_gate();
  test_already_deflated_is_left_alone();
  test_encoder_reuse();
  std::printf("%d checks, %d failures\n", g_checks, g_failures);
  return g_failures == 0 ? 0 : 1;
}
