// The synthetic source renders one BGRA picture and feeds both the tile
// payload and the stream encoder from it. These checks pin the half that is
// easy to get wrong: the pixels the tile payload carries and the pixels the
// renderer hands to the encoder must be the same picture, or a viewer on the
// stream shows something the tiles beside it never had.
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

#include "protocol/frame_packet.h"
#include "test_pattern.h"

namespace {

int g_failures = 0;
int g_checks = 0;

void expect(bool ok, const char* what) {
  ++g_checks;
  if (!ok) {
    ++g_failures;
    std::fprintf(stderr, "FAIL: %s\n", what);
  }
}

molink::test_pattern_options pattern(uint32_t seq = 0) {
  molink::test_pattern_options opts;
  opts.width = 320;
  opts.height = 200;
  opts.tile = 64;
  (void)seq;
  return opts;
}

/// The renderer and the payload builder must describe the same picture: every
/// tile byte in the payload equals the matching pixel of the rendered buffer.
void test_render_matches_tiles() {
  const molink::test_pattern_options opts = pattern();
  std::vector<uint8_t> pixels;
  std::string err;
  const uint32_t seq = 7;
  expect(molink::render_test_frame(seq, opts, pixels, err),
         "the pattern renders");
  expect(pixels.size() == static_cast<std::size_t>(opts.width) * opts.height * 4u,
         "the renderer fills exactly one BGRA picture");

  std::vector<uint8_t> payload;
  bool keyframe = false;
  expect(molink::build_test_frame_payload(seq, opts, payload, keyframe, err),
         "the tile payload builds");

  molink::protocol::parsed_frame frame;
  expect(molink::protocol::parse_frame_payload(payload.data(), payload.size(),
                                               frame, err),
         "the tile payload parses");
  expect(!frame.tiles.empty(), "the payload carries tiles");

  bool same = true;
  const std::size_t stride = static_cast<std::size_t>(opts.width) * 4u;
  for (const molink::protocol::tile_view& tile : frame.tiles) {
    for (uint16_t y = 0; y < tile.h && same; ++y) {
      const std::size_t offset =
          (static_cast<std::size_t>(tile.y + y) * stride) +
          static_cast<std::size_t>(tile.x) * 4u;
      const std::size_t row = static_cast<std::size_t>(tile.w) * 4u;
      if (tile.size < (static_cast<std::size_t>(y) + 1) * row) {
        same = false;
        break;
      }
      if (std::memcmp(tile.data + static_cast<std::size_t>(y) * row,
                      pixels.data() + offset, row) != 0) {
        same = false;
      }
    }
  }
  expect(same, "every tile byte matches the rendered picture");
}

/// A picture that never changes would make the movement policy and the
/// stream's P frames look healthy while the viewer sees a frozen screen.
void test_frames_advance() {
  const molink::test_pattern_options opts = pattern();
  std::vector<uint8_t> first;
  std::vector<uint8_t> second;
  std::string err;
  expect(molink::render_test_frame(1, opts, first, err), "frame 1 renders");
  expect(molink::render_test_frame(2, opts, second, err), "frame 2 renders");
  expect(first.size() == second.size(), "successive frames are the same size");
  expect(first != second, "successive frames differ");
}

void test_keyframe_cadence() {
  const molink::test_pattern_options opts = pattern();
  std::vector<uint8_t> payload;
  std::string err;
  bool keyframe = false;
  expect(molink::build_test_frame_payload(60, opts, payload, keyframe, err),
         "frame 60 builds");
  expect(keyframe, "every 60th frame is a keyframe");
  expect(molink::build_test_frame_payload(61, opts, payload, keyframe, err),
         "frame 61 builds");
  expect(!keyframe, "a frame between keyframes is a delta");
  expect(molink::build_test_frame_payload(61, opts, payload, keyframe, err,
                                          /*force_keyframe=*/true),
         "a forced keyframe builds");
  expect(keyframe, "force_keyframe marks the frame");
}

void test_bad_geometry() {
  molink::test_pattern_options opts = pattern();
  opts.width = 0;
  std::vector<uint8_t> pixels;
  std::string err;
  expect(!molink::render_test_frame(0, opts, pixels, err),
         "a zero-width pattern is refused");
  expect(!err.empty(), "the refusal explains itself");
}

}  // namespace

int main() {
  test_render_matches_tiles();
  test_frames_advance();
  test_keyframe_cadence();
  test_bad_geometry();
  if (g_failures == 0) {
    std::printf("test_pattern: %d checks passed\n", g_checks);
    return 0;
  }
  std::fprintf(stderr, "test_pattern: %d of %d checks failed\n", g_failures,
               g_checks);
  return 1;
}
