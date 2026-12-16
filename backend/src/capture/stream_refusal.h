#pragma once

#include <cstddef>
#include <cstdint>
#include <vector>

#include "capture/stream_routing.h"

namespace molink {

/// Why this viewer set is not on a video stream, or why one frame was refused.
///
/// The values are what the welcome / `stream-status` message reports and what
/// the host log names. A blank picture with no reason in the log is what made
/// the "stream refused ... size=0" report take a whole day to explain: the
/// tile path carries no stream payload, so `size` was always zero and nothing
/// said the picture was never supposed to be a stream.
enum class stream_reason : uint8_t {
  none,                ///< streaming, or tiles by the user's own choice
  tiles_mode,          ///< the host's video_mode is "tiles"
  no_viewer,           ///< this viewer decodes no stream rung at all
  no_encoder,          ///< the host has no stream encoder at all
  no_shared,           ///< host and viewer codec sets do not overlap
  pinned_missing,      ///< the pinned codec is not encodable on this host
  pinned_undecodable,  ///< the pinned codec is not decodable by this viewer
  first_frame_empty,   ///< the encoder has produced no picture yet
  tile_refused,        ///< the transport refused a tile frame repeatedly
};

/// Short wire name, used in `welcome.stream_reason`, the log and the tests.
inline const char* stream_reason_name(stream_reason reason) {
  switch (reason) {
    case stream_reason::tiles_mode:
      return "tiles-mode";
    case stream_reason::no_viewer:
      return "viewer-no-stream-codec";
    case stream_reason::no_encoder:
      return "host-no-stream-encoder";
    case stream_reason::no_shared:
      return "no-shared-codec";
    case stream_reason::pinned_missing:
      return "pinned-codec-unavailable";
    case stream_reason::pinned_undecodable:
      return "pinned-codec-undecodable";
    case stream_reason::first_frame_empty:
      return "first-frame-empty";
    case stream_reason::tile_refused:
      return "tile-refused";
    case stream_reason::none:
    default:
      return "none";
  }
}

/// Why the plan cannot stream, for the welcome and the one-line log.
///
/// `pinned` is the explicitly pinned rung (or `none` in auto mode), so the
/// reason distinguishes "this host cannot encode the codec the user pinned"
/// from "nobody shares a codec". The capture/encoder availability is folded
/// into @p host; a host capable of no rung at all reports `no_encoder`
/// instead of pretending the viewer is at fault.
inline stream_reason stream_plan_reason(
    const std::vector<viewer_stream_caps>& viewers,
    const host_stream_caps& host, bool av1_auto, stream_choice pinned,
    bool explicit_pin, bool video_mode_tiles) {
  if (video_mode_tiles) return stream_reason::tiles_mode;
  if (viewers.empty()) return stream_reason::no_viewer;
  if (explicit_pin) {
    if (pinned == stream_choice::none) {
      // The pin is real but this host has no such encoder (or AV1 is off).
      return stream_reason::pinned_missing;
    }
    for (const viewer_stream_caps& viewer : viewers) {
      if (!viewer.decodes(pinned)) return stream_reason::pinned_undecodable;
    }
    return stream_reason::none;
  }
  bool viewer_decodes_any = false;
  for (const viewer_stream_caps& viewer : viewers) {
    viewer_decodes_any = viewer_decodes_any || viewer.av1 || viewer.vp9 ||
                         viewer.vp8 || viewer.h264;
  }
  if (!viewer_decodes_any) return stream_reason::no_viewer;
  bool host_encodes_any = false;
  for (const stream_choice codec :
       {stream_choice::av1, stream_choice::vp9, stream_choice::vp8,
        stream_choice::h264}) {
    if (!host.encodes(codec)) continue;
    if (codec == stream_choice::av1 && !av1_auto) continue;
    host_encodes_any = true;
  }
  if (!host_encodes_any) return stream_reason::no_encoder;
  const stream_routing plan = plan_stream_routing(viewers, host, av1_auto,
                                                  stream_choice::none, false);
  if (plan.usable) return stream_reason::none;
  return stream_reason::no_shared;
}

/// The rung this host actually streams with, plus the reason it is on tiles.
///
/// The supervisor has a plan, a viewer set, a host capability set and the
/// refusal history; this folds them into the one decision both the log and the
/// capture flags use. Every tiles answer carries a reason, so the log can say
/// `stream choice=0 reason=no-shared-codec` instead of leaving the field with
/// a blank picture and an unexplained `size=0` refusal line.
struct stream_route_decision {
  stream_choice choice = stream_choice::none;
  stream_reason reason = stream_reason::none;
};

/// Decides the stream rung for one supervisor tick.
///
/// @param live          at least one viewer is watching (and not idle)
/// @param stream_allowed the host mode/pin allows the stream at all
/// @param tiles_choice  the user picked tiles explicitly (mode or preference)
/// @param fallback      the refusal history asked for tiles right now
inline stream_route_decision decide_stream_route(
    bool live, bool stream_allowed, bool tiles_choice,
    const stream_routing& plan,
    const std::vector<viewer_stream_caps>& viewers,
    const host_stream_caps& host, bool av1_auto, stream_choice pinned,
    bool explicit_pin, bool fallback, stream_reason fallback_reason) {
  stream_route_decision decision;
  if (!live || viewers.empty()) {
    // Nobody watching is not a codec problem: tiles are the honest picture
    // and the reason log must not claim one.
    return decision;
  }
  if (fallback) {
    decision.reason = fallback_reason;
    return decision;
  }
  decision.reason = stream_plan_reason(viewers, host, av1_auto, pinned,
                                       explicit_pin, tiles_choice);
  // `stream_plan_reason` already names tiles-mode, a missing pin, no viewer
  // codec, no host encoder and no shared rung. The host can still have
  // released the stream for its own reason (video mode off), which the plan
  // does not know about.
  if (!stream_allowed && decision.reason == stream_reason::none) {
    decision.reason = stream_reason::tiles_mode;
  }
  if (!stream_allowed || !plan.usable) return decision;
  decision.choice = plan.primary;
  decision.reason = stream_reason::none;
  return decision;
}

/// What the session does after one frame was refused by the transport.
enum class refusal_recovery : uint8_t {
  /// An absolute tile frame: replay the same frame on the next tick. Tiles are
  /// not predicted, so the viewer's picture is still valid and no keyframe is
  /// needed -- asking for one is what turned a full backlog into an endless
  /// full-screen keyframe storm (each refused ~250 KB keyframe requested the
  /// next one).
  retry,
  /// A stateful stream frame: the reference chain broke, so ask the capture
  /// for a fresh baseline and restart from it.
  keyframe,
  /// Too many refusals (or the encoder never produced a picture): stop trying
  /// to hold the stream and stay on tiles, with `stream_reason` saying why.
  fall_back,
};

/// The frame class a refusal concerns. Tiles are absolute, stream frames are
/// predicted, and an empty stream picture is "the encoder has nothing yet".
enum class refused_frame_kind : uint8_t {
  tile,
  stream,
  empty_stream,
};

/// Consecutive refusals (within `window_ms`) after which the session gives up
/// on the path it was on. A momentary queue spike must not trip it, and a
/// permanent one must not retry forever.
inline constexpr int kRefusalFallbackLimit = 20;
inline constexpr uint64_t kRefusalWindowMs = 5000;

/// Decides how the session recovers from a refused frame.
///
/// @param kind        what was refused (see @ref refused_frame_kind)
/// @param consecutive refusals in a row, including this one (>= 1)
/// @param first_ms    monotonic ms of the first refusal in this run
/// @param now_ms      monotonic ms now
inline refusal_recovery plan_refusal_recovery(
    refused_frame_kind kind, int consecutive, uint64_t first_ms,
    uint64_t now_ms, int limit = kRefusalFallbackLimit,
    uint64_t window_ms = kRefusalWindowMs) {
  if (consecutive <= 0) consecutive = 1;
  const bool sustained =
      consecutive >= limit && now_ms >= first_ms &&
      now_ms - first_ms <= window_ms;
  if (kind == refused_frame_kind::tile) {
    return sustained ? refusal_recovery::fall_back : refusal_recovery::retry;
  }
  if (kind == refused_frame_kind::empty_stream) {
    // An empty stream picture is only tolerable while the encoder warms up:
    // it is the first frames of a session. Past the limit the viewer has
    // waited long enough that tiles are the honest answer.
    return sustained ? refusal_recovery::fall_back : refusal_recovery::retry;
  }
  return sustained ? refusal_recovery::fall_back : refusal_recovery::keyframe;
}

}  // namespace molink
