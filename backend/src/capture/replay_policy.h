#pragma once

#include <algorithm>
#include <cstdint>
#include <deque>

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

/// What the sender must do when the replay decision is `skip_to_latest`.
///
/// The point of skipping the backlog is to discard obsolete pictures, not the
/// newest one: the sender must always transmit the newest frame immediately.
/// Tiles are self-contained (the tile clock repairs skipped cells). A stream
/// delta references the previous picture, so skipping the chain means it
/// cannot be decoded; the sender asks the capture for one fresh keyframe
/// instead of sending an empty frame or replaying an old history keyframe.
struct skip_to_latest_plan {
  bool send_latest = true;
  bool request_keyframe = false;
};

inline skip_to_latest_plan plan_skip_to_latest(bool stream_delta,
                                               bool latest_is_keyframe) {
  skip_to_latest_plan plan;
  if (!stream_delta || latest_is_keyframe) {
    plan.send_latest = true;
    return plan;
  }
  plan.send_latest = false;
  plan.request_keyframe = true;
  return plan;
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

/// Capture sequence of the newest stream keyframe a slow viewer can restart
/// from, or -1 when the history within reach holds none.
///
/// A viewer painting slower than the capture sees the keyframe the previous
/// tick asked for already overtaken by deltas: the tick lands on a delta it
/// cannot apply and asks again, so the picture never restarts. The newest
/// keyframe is intra-coded, so everything between it and the newest picture
/// can be dropped without breaking the decode chain.
///
/// @param first oldest capture sequence still worth sending this tick.
/// @param latest newest capture sequence.
/// @param is_keyframe predicate over a sequence number; false when the frame
///        has left the history or is not a keyframe.
template <typename IsKeyframe>
inline int64_t newest_keyframe_seq(uint32_t first, uint32_t latest,
                                   IsKeyframe is_keyframe) {
  if (first > latest) return -1;
  const uint32_t span = (std::min)(latest - first, kReplayMaxFrames - 1);
  for (uint32_t back = 0; back <= span; ++back) {
    const uint32_t seq = latest - back;
    if (is_keyframe(seq)) return static_cast<int64_t>(seq);
  }
  return -1;
}

/// How many pictures a viewer may hold unpainted, from the paint cadence the
/// host measured.
///
/// `kAckWindowFrames` is a constant, so it describes a 30 fps viewer (three
/// frames = 100 ms of queue). A viewer painting once a second was given the
/// same three frames: it acknowledged one picture per second and the host
/// refilled the window immediately, so it still received 2.6 pictures a second
/// (issue #512). The window is therefore narrowed by the interval between the
/// viewer's acknowledgements: at 800 ms (1.25 fps and slower) one picture, at
/// 400 ms two, otherwise the constant.
///
/// The thresholds are deliberately coarse. The interval is measured from
/// acknowledgements, so it also reflects how often pictures arrive: a viewer
/// that paints four times a second sees about 500 ms between acks even though
/// it is fine, and pinning that viewer to a single picture cost it a third of
/// its frames in the acceptance run (2.3 fps against 3.7). Only a viewer that
/// is clearly slower than that, and therefore clearly paying for pictures it
/// cannot paint, is narrowed to one.
///
/// A viewer that has not acknowledged twice yet keeps the full window; the
/// rule only narrows a cadence the host has actually measured.
///
/// @param ack_interval_ms measured interval between acknowledgements, 0 when
///        there is no measurement yet.
/// @param window_frames the constant window (`kAckWindowFrames`).
inline int viewer_ack_window(uint64_t ack_interval_ms, int window_frames) {
  if (window_frames < 1) return 1;
  if (ack_interval_ms == 0) return window_frames;
  constexpr uint64_t kOnePictureMs = 800;
  constexpr uint64_t kTwoPicturesMs = 400;
  if (ack_interval_ms >= kOnePictureMs) return 1;
  if (ack_interval_ms >= kTwoPicturesMs) return window_frames < 2 ? 1 : 2;
  return window_frames;
}

/// The time the send window is measured against: the newest acknowledgement,
/// or -- before the first one arrives -- the time the first picture went out.
///
/// Without the second case the window has nothing to compare against, so it
/// lets every tick through: a viewer painting once a second was handed the
/// whole capture while its first ack was in flight (30 pictures in the first
/// second of a measured run). The first send is a real timestamp for the same
/// grace rule; a viewer that never acknowledges still falls back to unlimited
/// sending after the stale timeout, which is the caller's check.
///
/// @param ack_ms last acknowledgement, 0 when none has arrived yet.
/// @param first_send_ms when the first picture went to this viewer, 0 before
///        anything was sent.
/// @param unpainted_frames pictures sent and not acknowledged.
inline uint64_t viewer_window_reference_ms(uint64_t ack_ms,
                                           uint64_t first_send_ms,
                                           int unpainted_frames) {
  if (ack_ms != 0) return ack_ms;
  if (unpainted_frames <= 0) return 0;
  return first_send_ms;
}

/// True when a viewer already holds a full window of unpainted pictures, so
/// sending another one would only lengthen a queue it cannot drain.
///
/// `note_viewer()` lowers the send rate when a viewer's paint sample says it
/// cannot keep up, but a rate is not a queue bound: a viewer painting at
/// 0.9 fps was still sent a picture every interval and held three to five
/// unpainted. The push loop asks this before each send; the viewer is passed
/// over until it has painted what it already has, so the window -- not the
/// clock -- is what bounds the queue (issue #509).
///
/// Only a viewer that acknowledges is held back, and only while its
/// acknowledgement is fresh: a viewer that stopped acknowledging (hidden tab,
/// half-open socket) must not lose the video path for good — the stale window
/// hands it back to the old behaviour instead of pinning it at zero frames.
///
/// @param unpainted_frames pictures sent and not acknowledged yet.
/// @param ack_ms last acknowledgement, 0 when the viewer never sent one.
/// @param ack_stale_ms age after which an acknowledgement stops counting.
/// @param window_frames the send window (`kAckWindowFrames`).
inline bool viewer_window_holds_send(int unpainted_frames, bool frame_ack,
                                     uint64_t ack_ms, uint64_t now_ms,
                                     uint64_t ack_stale_ms,
                                     int window_frames) {
  if (!frame_ack || window_frames < 1) return false;
  if (ack_ms == 0 || now_ms < ack_ms || now_ms - ack_ms > ack_stale_ms) {
    return false;
  }
  return unpainted_frames >= window_frames;
}

/// Remembers the pictures put on the wire so the host can report how many the
/// viewer has not painted yet.
///
/// `/api/stats` used to report `last_capture_seq - viewer_ack_seq`. Both ends
/// are *capture* sequences, so the difference is a distance in the capture
/// stream, not a queue length: a 5 fps push on a 30 fps capture is five or six
/// sequences apart even when the viewer has painted everything it was sent
/// (issue #509; 29 reported for a viewer receiving ~5 pictures a second).
/// Counting the frames actually sent is what the acknowledgement window talks
/// about.
///
/// `sent` holds the capture sequence of every picture sent and not yet
/// acknowledged, oldest first.
inline void viewer_note_sent(std::deque<int64_t>& sent, int64_t seq) {
  sent.push_back(seq);
  // A viewer that never acknowledges must not grow this without bound; the
  // normal bound is the acknowledgement itself.
  constexpr std::size_t kMaxTracked = 256;
  while (sent.size() > kMaxTracked) sent.pop_front();
}

/// Drops the pictures the viewer has painted.
inline void viewer_prune_acked(std::deque<int64_t>& sent, int64_t acked_seq) {
  while (!sent.empty() && sent.front() <= acked_seq) sent.pop_front();
}

/// How the host learns that a viewer which sends no `viewer-frames` is still
/// falling behind: it sends a small `ping` and times the `pong`.
///
/// The viewer's application only answers after it has read through everything
/// queued ahead of the probe, so the round trip is the delay the viewer is
/// really paying -- including data sitting in its kernel receive buffer,
/// which is already acknowledged and therefore invisible to any sender-side
/// byte count. One probe is outstanding at a time; a viewer that answers
/// regularly gets its video held while a probe is overdue, which stops the
/// host feeding frames into a queue the viewer cannot drain.
///
/// A viewer that never answers (`answered` false) is never held back, so an
/// older client keeps receiving video exactly as before.
constexpr uint64_t kLinkProbeIntervalMs = 100;
constexpr uint64_t kLinkProbeStaleMs = 5000;
constexpr double kLinkQueueAllowanceMs = 100.0;

/// True when the next probe is due: never probed yet, or the interval since
/// the last probe has elapsed.
inline bool link_probe_due(uint64_t last_probe_ms, uint64_t now_ms) {
  if (last_probe_ms == 0) return true;
  return now_ms >= last_probe_ms &&
         now_ms - last_probe_ms >= kLinkProbeIntervalMs;
}

/// True when an outstanding probe has waited longer than the viewer's own base
/// latency plus the queue allowance. `base_rtt_ms` is the smallest round trip
/// measured so far; 0 is treated as an unmeasured baseline.
inline bool link_probe_holds_video(uint64_t probe_sent_ms, bool answered,
                                   double base_rtt_ms, uint64_t now_ms) {
  if (!answered || probe_sent_ms == 0 || now_ms < probe_sent_ms) return false;
  const double waited = static_cast<double>(now_ms - probe_sent_ms);
  return waited >= base_rtt_ms + kLinkQueueAllowanceMs;
}

}  // namespace molink
