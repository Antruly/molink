#pragma once

#include <cstdint>

namespace molink {

inline constexpr uint32_t kReplayMaxFrames = 60;
inline constexpr uint64_t kReplayMaxAgeUs = 1000000ULL;

enum class replay_action {
  replay,
  skip_to_latest,
  request_keyframe,
};

inline replay_action choose_replay_action(uint32_t missing_frames,
                                          uint64_t oldest_frame_age_us,
                                          bool has_image) {
  const bool exceeded = missing_frames > kReplayMaxFrames ||
                        oldest_frame_age_us > kReplayMaxAgeUs;
  if (!exceeded) return replay_action::replay;
  return has_image ? replay_action::skip_to_latest
                   : replay_action::request_keyframe;
}

/// True when a pushed, acknowledging viewer should be given only the newest
/// picture instead of the capture backlog.
///
/// The push clock lowers its send rate for a slow viewer, but one tick still
/// replays every capture frame since the last send: a viewer painting 1 fps on
/// a 30 fps capture was still handed all 30 pictures a second, so the bytes
/// followed the capture rate and not the paint rate (issue #500: 72 259 kbps
/// to the slowest viewer). Anything past the ack window is a picture it cannot
/// paint before the next one arrives.
///
/// Tiles jump straight to the newest delta -- the tile clock repairs the cells
/// in between. A stream delta references the picture before it, so the caller
/// has to restart from a keyframe instead.
///
/// @param missing_frames frames between the last send and the newest capture;
///        1 means there is nothing to skip.
inline bool viewer_backlog_beyond_window(int window_frames, bool push,
                                         bool frame_ack,
                                         uint32_t missing_frames) {
  if (!push || !frame_ack || window_frames < 1) return false;
  return missing_frames > static_cast<uint32_t>(window_frames);
}

}  // namespace molink
