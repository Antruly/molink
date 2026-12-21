#pragma once

#include <cstdint>
#include <string>
#include <vector>

namespace molink {

/// Animated BGRA test pattern. Used as the synthetic capture source, and as
/// the fallback when no display is reachable, so the protocol and renderer can
/// be exercised without a screen.
struct test_pattern_options {
  uint16_t width = 640;
  uint16_t height = 360;
  uint16_t tile = 128;

  /// Largest total frame payload this source will produce.
  static constexpr std::size_t kMaxBytes = 16u * 1024u * 1024u;
};

/// Builds a FRAME payload for frame @p frame_seq. Every 60th frame is marked
/// as a keyframe, so both the keyframe and delta paths get exercised.
/// @p force_keyframe marks this frame as a keyframe regardless: a source that
/// changes size (a monitor switch) has to restart the chain, exactly like a
/// real backend does.
bool build_test_frame_payload(uint32_t frame_seq,
                              const test_pattern_options& opts,
                              std::vector<uint8_t>& out, bool& keyframe,
                              std::string& err, bool force_keyframe = false);

/// Renders frame @p frame_seq as one packed BGRA picture (stride = width * 4),
/// with exactly the pixels `build_test_frame_payload` puts in its tiles. A
/// capture backend that runs the tile path and the stream encoder from the
/// same picture needs the raw pixels, because the encoders take a screen
/// buffer rather than tiles; keeping both on one renderer is what makes a
/// synthetic stream frame show the same content as the tiles beside it.
bool render_test_frame(uint32_t frame_seq, const test_pattern_options& opts,
                       std::vector<uint8_t>& out, std::string& err);

}  // namespace molink
