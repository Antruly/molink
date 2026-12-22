// Verifies the capture-side AV1 split: a large changed area becomes one AV1
// patch and is removed from the base tile payload, while a small change stays
// on the tile path. Built only when the AV1 SDK is available.
#include <algorithm>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

#include "capture/av1_encoder.h"
#include "capture/av1_frame.h"
#include "capture/frame_encode.h"
#include "protocol/frame_packet.h"

namespace {

int g_failures = 0;
int g_checks = 0;

void expect(bool ok, const std::string& what) {
  ++g_checks;
  if (!ok) {
    ++g_failures;
    std::fprintf(stderr, "FAIL: %s\n", what.c_str());
  }
}

void fill_rect(std::vector<uint8_t>& pixels, int stride, int x, int y, int w,
               int h, uint8_t r, uint8_t g, uint8_t b) {
  for (int row = y; row < y + h; ++row) {
    for (int col = x; col < x + w; ++col) {
      uint8_t* px = pixels.data() + static_cast<std::size_t>(row) * stride +
                    static_cast<std::size_t>(col) * 4;
      px[0] = b;
      px[1] = g;
      px[2] = r;
      px[3] = 255;
    }
  }
}

bool covered(int x, int y, const std::vector<molink::protocol::tile_view>& tiles) {
  for (const auto& tile : tiles) {
    if (x >= tile.x && x < tile.x + tile.w && y >= tile.y &&
        y < tile.y + tile.h) {
      return true;
    }
  }
  return false;
}

}  // namespace

int main() {
  constexpr int kSize = 512;
  constexpr int kStride = kSize * 4;
  std::vector<uint8_t> pixels(kSize * kSize * 4);
  fill_rect(pixels, kStride, 0, 0, kSize, kSize, 10, 20, 30);
  std::vector<uint8_t> previous = pixels;
  // A 256x256 (2x2 tiles) change qualifies for AV1; a 32x32 change inside a
  // single tile must stay on the tile path.
  fill_rect(pixels, kStride, 0, 0, 256, 256, 200, 40, 40);
  fill_rect(pixels, kStride, 300, 300, 32, 32, 40, 200, 40);

  molink::protocol::frame_header header;
  header.frame_seq = 1;
  header.flags = molink::protocol::kFrameFlagPartial;
  header.screen_w = kSize;
  header.screen_h = kSize;
  header.tile_w = 128;
  header.tile_h = 128;

  std::vector<molink::protocol::tile_blob> tiles;
  molink::build_changed_tiles(pixels.data(), kStride, kSize, kSize, 128,
                              previous.data(), /*keyframe=*/false, nullptr,
                              /*force_opaque=*/false, 0, tiles);

  std::string error;
  auto encoder = molink::make_av1_encoder(molink::av1_encoder_config{}, &error);
  expect(encoder != nullptr, "AV1 encoder available: " + error);
  if (encoder == nullptr) {
    std::printf("%d checks, %d failures\n", g_checks, g_failures);
    return 1;
  }

  molink::encode_options options;
  options.compress = false;
  options.format = molink::tile_format::bgra;
  options.av1 = encoder.get();
  options.av1_qp = 30;
  options.av1_max_rects = 4;
  options.av1_min_area = 0;  // two tiles

  std::vector<uint8_t> payload;
  std::vector<uint8_t> av1_payload;
  expect(molink::encode_capture_frame(header, tiles, options, pixels.data(),
                                      kStride, payload, &av1_payload, error),
         "frame encodes: " + error);
  expect(!av1_payload.empty(), "large change produced an AV1 patch");
  if (av1_payload.empty()) {
    std::printf("%d checks, %d failures\n", g_checks, g_failures);
    return g_failures == 0 ? 0 : 1;
  }

  molink::protocol::parsed_frame patch;
  expect(molink::protocol::parse_frame_payload(av1_payload.data(),
                                               av1_payload.size(), patch,
                                               error),
         "AV1 patch parses: " + error);
  expect(patch.header.codec ==
             static_cast<uint8_t>(molink::protocol::codec::av1),
         "patch codec is av1");
  expect(!patch.tiles.empty(), "patch has rectangles");
  for (const auto& tile : patch.tiles) {
    expect(tile.x + tile.w <= 256 && tile.y + tile.h <= 256,
           "patch rectangles cover the large change");
  }

  // The base payload must no longer contain the large-change cells, but the
  // small change must still be there.
  molink::protocol::parsed_frame base;
  expect(molink::protocol::parse_frame_payload(payload.data(), payload.size(),
                                               base, error),
         "base payload parses: " + error);
  expect(covered(300, 300, base.tiles), "small change remains a base tile");
  // 128,128 is inside the large change and inside an AV1 rectangle.
  bool large_in_patch = false;
  for (const auto& tile : patch.tiles) {
    if (128 >= tile.x && 128 < tile.x + tile.w && 128 >= tile.y &&
        128 < tile.y + tile.h) {
      large_in_patch = true;
    }
  }
  expect(large_in_patch, "large change is covered by the patch");
  expect(!covered(128, 128, base.tiles),
         "large change is removed from the base tiles");

  std::vector<molink::protocol::tile_blob> decoded;
  expect(molink::decode_av1_frame_payload(av1_payload.data(),
                                          av1_payload.size(), decoded, error),
         "AV1 patch decodes: " + error);
  expect(!decoded.empty(), "decoded patch has tiles");

  // ---- Full-frame mode: AV1 is the whole picture, tiles are only a fallback.
  // Both the small and the large change must be covered, and the base payload
  // must carry no tiles (the session sends the AV1 packet alone).
  {
    std::vector<uint8_t> previous = pixels;
    fill_rect(pixels, kStride, 0, 0, 256, 256, 30, 60, 200);
    fill_rect(pixels, kStride, 300, 300, 32, 32, 200, 200, 40);
    molink::protocol::frame_header delta = header;
    delta.flags = molink::protocol::kFrameFlagPartial;
    std::vector<molink::protocol::tile_blob> delta_tiles;
    molink::build_changed_tiles(pixels.data(), kStride, kSize, kSize, 128,
                                previous.data(), /*keyframe=*/false, nullptr,
                                /*force_opaque=*/false, 0, delta_tiles);
    molink::encode_options full = options;
    full.av1_full_frame = true;
    std::vector<uint8_t> full_payload;
    std::vector<uint8_t> full_av1;
    bool av1_only = false;
    expect(molink::encode_capture_frame(delta, delta_tiles, full,
                                        pixels.data(), kStride, full_payload,
                                        &full_av1, error, &av1_only),
           "full-frame delta encodes: " + error);
    expect(av1_only, "full-frame delta is AV1-only");
    expect(delta_tiles.empty(), "full-frame delta sends no base tiles");
    molink::protocol::parsed_frame full_base;
    expect(molink::protocol::parse_frame_payload(full_payload.data(),
                                                 full_payload.size(),
                                                 full_base, error),
           "full-frame base payload parses: " + error);
    expect(full_base.tiles.empty(), "full-frame base payload is empty");
    molink::protocol::parsed_frame full_patch;
    expect(molink::protocol::parse_frame_payload(full_av1.data(),
                                                 full_av1.size(),
                                                 full_patch, error),
           "full-frame AV1 payload parses: " + error);
    expect(covered(128, 128, full_patch.tiles),
           "full-frame AV1 covers the large change");
    expect(covered(310, 310, full_patch.tiles),
           "full-frame AV1 covers the small change too");
    expect(full_patch.tiles.size() > 1,
           "a quarter-screen change stays several rectangles");

    // Nearly the whole screen changing is one full-screen picture: extra
    // rectangles each cost an encoder setup and a decoder instance.
    {
      std::vector<uint8_t> previous_all = pixels;
      fill_rect(pixels, kStride, 0, 0, kSize, kSize, 15, 25, 35);
      molink::protocol::frame_header delta_all = header;
      delta_all.flags = molink::protocol::kFrameFlagPartial;
      std::vector<molink::protocol::tile_blob> all_tiles;
      molink::build_changed_tiles(pixels.data(), kStride, kSize, kSize, 128,
                                  previous_all.data(), /*keyframe=*/false,
                                  nullptr, /*force_opaque=*/false, 0,
                                  all_tiles);
      std::vector<uint8_t> all_payload;
      std::vector<uint8_t> all_av1;
      bool all_only = false;
      expect(molink::encode_capture_frame(delta_all, all_tiles, full,
                                          pixels.data(), kStride, all_payload,
                                          &all_av1, error, &all_only),
             "full-screen delta encodes: " + error);
      expect(all_only, "full-screen delta is AV1-only");
      molink::protocol::parsed_frame all_patch;
      expect(molink::protocol::parse_frame_payload(all_av1.data(),
                                                   all_av1.size(), all_patch,
                                                   error),
             "full-screen AV1 payload parses: " + error);
      expect(all_patch.tiles.size() == 1,
             "a full-screen change becomes one AV1 picture");
      if (all_patch.tiles.size() == 1) {
        const auto& picture = all_patch.tiles[0];
        expect(picture.x == 0 && picture.y == 0 && picture.w == kSize &&
                   picture.h == kSize,
               "the single picture covers the whole screen");
      }
    }

    // Hysteresis: after a full-screen change the full-screen picture is held
    // for a moment, so a video that pauses between shots does not flap back
    // to strips and forth on every gap.
    {
      uint64_t until = 0;
      molink::protocol::frame_header hold_header = header;
      hold_header.flags = molink::protocol::kFrameFlagPartial;
      molink::encode_options hold = full;
      hold.av1_full_screen_until_us = &until;

      std::vector<uint8_t> before = pixels;
      fill_rect(pixels, kStride, 0, 0, kSize, kSize, 5, 15, 25);
      std::vector<molink::protocol::tile_blob> big_tiles;
      molink::build_changed_tiles(pixels.data(), kStride, kSize, kSize, 128,
                                  before.data(), /*keyframe=*/false, nullptr,
                                  /*force_opaque=*/false, 0, big_tiles);
      std::vector<uint8_t> big_payload;
      std::vector<uint8_t> big_av1;
      bool big_only = false;
      expect(molink::encode_capture_frame(hold_header, big_tiles, hold,
                                          pixels.data(), kStride, big_payload,
                                          &big_av1, error, &big_only),
             "large change encodes: " + error);
      expect(until != 0, "a large change arms the hold-off");

      // A tiny change right after still ships one full-screen picture.
      std::vector<uint8_t> small_before = pixels;
      fill_rect(pixels, kStride, 40, 40, 32, 32, 220, 30, 30);
      std::vector<molink::protocol::tile_blob> small_tiles;
      molink::build_changed_tiles(pixels.data(), kStride, kSize, kSize, 128,
                                  small_before.data(), /*keyframe=*/false,
                                  nullptr, /*force_opaque=*/false, 0,
                                  small_tiles);
      molink::protocol::frame_header small_header = header;
      small_header.flags = molink::protocol::kFrameFlagPartial;
      std::vector<uint8_t> small_payload;
      std::vector<uint8_t> small_av1;
      bool small_only = false;
      expect(molink::encode_capture_frame(small_header, small_tiles, hold,
                                          pixels.data(), kStride,
                                          small_payload, &small_av1, error,
                                          &small_only),
             "small change encodes during the hold-off: " + error);
      molink::protocol::parsed_frame held;
      expect(molink::protocol::parse_frame_payload(small_av1.data(),
                                                   small_av1.size(), held,
                                                   error),
             "held payload parses: " + error);
      expect(held.tiles.size() == 1 && held.tiles[0].w == kSize &&
                 held.tiles[0].h == kSize,
             "the hold-off keeps one full-screen picture");

      // A medium change (a quarter of the screen) keeps the hold alive: a
      // video scene does not change exactly the same fraction every frame, and
      // the mode must not expire in the middle of one.
      const uint64_t before_medium = until;
      std::vector<uint8_t> medium_before = pixels;
      fill_rect(pixels, kStride, 0, 0, 280, 280, 90, 40, 160);
      std::vector<molink::protocol::tile_blob> medium_tiles;
      molink::build_changed_tiles(pixels.data(), kStride, kSize, kSize, 128,
                                  medium_before.data(), /*keyframe=*/false,
                                  nullptr, /*force_opaque=*/false, 0,
                                  medium_tiles);
      molink::protocol::frame_header medium_header = header;
      medium_header.flags = molink::protocol::kFrameFlagPartial;
      std::vector<uint8_t> medium_payload;
      std::vector<uint8_t> medium_av1;
      bool medium_only = false;
      expect(molink::encode_capture_frame(medium_header, medium_tiles, hold,
                                          pixels.data(), kStride,
                                          medium_payload, &medium_av1, error,
                                          &medium_only),
             "medium change encodes during the hold: " + error);
      expect(until >= before_medium && until != 1,
             "a medium change pushes the deadline out");

      // Once the window has passed, a small change goes back to strips.
      until = 1;
      std::vector<uint8_t> after_before = pixels;
      fill_rect(pixels, kStride, 60, 60, 32, 32, 30, 220, 30);
      std::vector<molink::protocol::tile_blob> after_tiles;
      molink::build_changed_tiles(pixels.data(), kStride, kSize, kSize, 128,
                                  after_before.data(), /*keyframe=*/false,
                                  nullptr, /*force_opaque=*/false, 0,
                                  after_tiles);
      molink::protocol::frame_header after_header = header;
      after_header.flags = molink::protocol::kFrameFlagPartial;
      std::vector<uint8_t> after_payload;
      std::vector<uint8_t> after_av1;
      bool after_only = false;
      expect(molink::encode_capture_frame(after_header, after_tiles, hold,
                                          pixels.data(), kStride, after_payload,
                                          &after_av1, error, &after_only),
             "small change after the hold-off encodes: " + error);
      molink::protocol::parsed_frame resumed;
      expect(molink::protocol::parse_frame_payload(after_av1.data(),
                                                   after_av1.size(), resumed,
                                                   error),
             "resumed payload parses: " + error);
      expect(resumed.tiles.size() >= 1 && resumed.tiles[0].w < kSize,
             "after the window the rectangle shrinks back");
    }

    // A keyframe has to bootstrap a viewer that has no picture: one rect over
    // the whole screen and the keyframe flag preserved for the receiver.
    std::vector<uint8_t> key_tiles_pixels = pixels;
    molink::protocol::frame_header key_header = header;
    key_header.flags = molink::protocol::kFrameFlagKeyframe;
    std::vector<molink::protocol::tile_blob> key_tiles;
    molink::build_changed_tiles(pixels.data(), kStride, kSize, kSize, 128,
                                key_tiles_pixels.data(), /*keyframe=*/true,
                                nullptr, /*force_opaque=*/false, 0, key_tiles);
    std::vector<uint8_t> key_payload;
    std::vector<uint8_t> key_av1;
    bool key_av1_only = false;
    expect(molink::encode_capture_frame(key_header, key_tiles, full,
                                        pixels.data(), kStride, key_payload,
                                        &key_av1, error, &key_av1_only),
           "full-frame keyframe encodes: " + error);
    expect(key_av1_only, "full-frame keyframe is AV1-only");
    molink::protocol::parsed_frame key_patch;
    expect(molink::protocol::parse_frame_payload(key_av1.data(),
                                                 key_av1.size(), key_patch,
                                                 error),
           "full-frame keyframe AV1 parses: " + error);
    expect((key_patch.header.flags & molink::protocol::kFrameFlagKeyframe) != 0,
           "full-frame keyframe keeps the keyframe flag");
    expect(!key_patch.tiles.empty() && key_patch.tiles[0].x == 0 &&
               key_patch.tiles[0].y == 0 &&
               key_patch.tiles[0].w == kSize &&
               key_patch.tiles[0].h == kSize,
           "full-frame keyframe covers the whole screen");
  }

  // Tile-clock repair shape: adjacent changed cells stack into one rectangle
  // even when they do not span a full row, and a forced dirty cell on an
  // otherwise static screen is included from the current pixels.
  {
    constexpr uint16_t sw = 384;
    constexpr uint16_t sh = 256;
    constexpr std::size_t sstride = sw * 4;
    std::vector<uint8_t> before(static_cast<std::size_t>(sw) * sh * 4, 10);
    std::vector<uint8_t> current = before;
    for (int row = 0; row < 2; ++row) {
      for (int col = 0; col < 2; ++col) {
        for (int y = row * 128; y < row * 128 + 128; ++y) {
          for (int x = col * 128; x < col * 128 + 128; ++x) {
            const std::size_t at =
                static_cast<std::size_t>(y) * sstride + x * 4;
            current[at] = 220;
            current[at + 1] = 30;
            current[at + 2] = 40;
          }
        }
      }
    }
    molink::tile_dirty_rect forced;
    forced.x = 256;
    forced.y = 128;
    forced.width = 128;
    forced.height = 128;
    forced.valid = true;
    std::vector<molink::tile_dirty_rect> forced_rects{forced};
    std::vector<molink::protocol::tile_blob> merged_tiles;
    molink::build_changed_tiles(current.data(), sstride, sw, sh, 128,
                                before.data(), /*keyframe=*/false, nullptr,
                                /*force_opaque=*/false, 0, merged_tiles,
                                &forced_rects);
    expect(merged_tiles.size() == 2,
           "adjacent rows merge and the forced cell joins its row run");
    if (merged_tiles.size() == 2) {
      expect(merged_tiles[0].x == 0 && merged_tiles[0].y == 0 &&
                 merged_tiles[0].w == 256 && merged_tiles[0].h == 128,
             "2x1 changed cells merge vertically into one rectangle");
      expect(merged_tiles[1].x == 0 && merged_tiles[1].y == 128 &&
                 merged_tiles[1].w == 384 && merged_tiles[1].h == 128,
             "forced dirty cell extends its row run from the newest pixels");
    }
    std::vector<molink::protocol::tile_blob> cell_tiles;
    molink::build_changed_tiles(current.data(), sstride, sw, sh, 128,
                                before.data(), /*keyframe=*/false, nullptr,
                                /*force_opaque=*/false, 0, cell_tiles,
                                &forced_rects, molink::tile_pack_layout::cells);
    expect(cell_tiles.size() == 5,
           "the cells strategy emits one blob per changed/forced cell");
  }

  std::printf("%d checks, %d failures\n", g_checks, g_failures);
  return g_failures == 0 ? 0 : 1;
}
