#pragma once

#include <algorithm>
#include <cstdint>

namespace molink {

/// Fixed send clock for a session that asked the host to push video.
///
/// The pull model answers every `request-frame`: the client sets the cadence
/// and pays a round trip per frame. For a moving picture that is the wrong
/// shape -- the host already has a newer frame while the request travels, and
/// a stalled client keeps asking for frames it cannot keep up with.
///
/// This clock is the host-side replacement: `due()` fires at the capture rate,
/// so the sender always offers the newest capture and stale intermediate
/// frames are simply never sent. `note_viewer()` closes the loop -- a viewer
/// that reports painting well below the clock halves it, and gets it back
/// once it keeps up again.
///
/// Pure and time-injected on purpose: the scheduling decision is the part
/// worth testing without a socket.
class video_push_clock {
 public:
  static constexpr int kMinFps = 5;
  /// A viewer that paints once a second may ask the clock for one frame a
  /// second. The 5 fps floor exists for the encoder and the tile path (a
  /// moving picture must not stop), but a viewer painting 1 fps pays for
  /// every picture it cannot draw: sending it 5 fps made the slowest viewer
  /// receive the most bytes. The floor only follows a *measured* paint rate,
  /// so a viewer that never reports one is unaffected.
  static constexpr int kMinViewerFps = 1;
  static constexpr int kDefaultFps = 30;
  /// Pressure must be gone this long before the clock recovers: the issue asks
  /// for hysteresis so a queue that crosses the threshold for one tick does
  /// not make the picture flap between 10 and 5 fps.
  static constexpr uint64_t kPressureRecoverMs = 2000;
  /// Frames a viewer may leave unpainted before the clock treats it as a
  /// backlog. Frame acknowledgements arrive per painted picture, so this is
  /// the send window in frames, not bytes: three frames at 30 fps is 100 ms
  /// of queue, and a viewer that needs longer is asking for a lower rate.
  static constexpr int kAckWindowFrames = 3;
  /// The rate drops one halving per second at most: a single late ack after a
  /// garbage collection pause must not collapse a 60 fps stream to 5 fps.
  static constexpr uint64_t kAckStepMs = 1000;
  /// The viewer has acknowledged everything in the window for this long before
  /// the clock recovers one step, so a picture hovering at the edge does not
  /// flap between two rates.
  static constexpr uint64_t kAckRecoverMs = 1000;

  explicit video_push_clock(int target_fps = kDefaultFps)
      : base_fps_(clamp_fps(target_fps)), fps_(base_fps_) {}

  /// Ceiling for the clock (the capture rate). A viewer that reported being
  /// behind keeps its lower rate; otherwise the clock follows the ceiling.
  void set_target_fps(int target_fps) {
    base_fps_ = clamp_fps(target_fps);
    fps_ = limited_ ? std::min(fps_, base_fps_) : base_fps_;
    // A pressure episode keeps the cap it entered with: raising the capture
    // ceiling while a queue is still draining must not raise the tile rate.
    if (pressure_limited_) fps_ = std::min(fps_, pressure_fps_);
    if (ack_limited_) fps_ = std::min(fps_, ack_fps_);
  }

  int target_fps() const { return base_fps_; }
  int fps() const { return fps_; }

  /// True when the send-side backlog or a single frame's encode cost is
  /// throttling the tile clock (issue #177). The frame rate is held at half
  /// the capture rate -- 10 fps becomes 5 -- and only recovers after
  /// kPressureRecoverMs without pressure.
  bool pressure_limited() const { return pressure_limited_; }

  /// True when a viewer's unacknowledged frames are holding the clock down.
  bool ack_limited() const { return ack_limited_; }

  /// True when a frame is due at @p now_ms. A due call advances the clock, so
  /// a skipped send (nothing new to show, or a refused transport) does not
  /// make the next frame late: the cadence stays fixed rather than drifting.
  bool due(uint64_t now_ms) {
    if (!started_) {
      started_ = true;
      last_ms_ = now_ms;
      return true;
    }
    const uint64_t interval = interval_ms();
    if (now_ms >= last_ms_ && now_ms - last_ms_ < interval) return false;
    last_ms_ = now_ms;
    return true;
  }

  /// Viewer feedback, at most once a second. Painting well below the clock
  /// with drops means the viewer, not the codec, is the limit: halve the
  /// rate. A viewer that keeps up recovers one step at a time, so a single
  /// good second does not immediately overload it again.
  void note_viewer(double paint_fps, int dropped, uint64_t now_ms) {
    if (last_viewer_ms_ != 0 && now_ms - last_viewer_ms_ < 1000) return;
    last_viewer_ms_ = now_ms;
    if (paint_fps <= 0.0) return;
    if (paint_fps < fps_ * 0.6 && dropped > 0) {
      limited_ = true;
      fps_ = std::max(kMinViewerFps, fps_ / 2);
    } else if (paint_fps >= fps_ * 0.9 && fps_ < base_fps_) {
      // The recovery step is relative to the rate in force, not to the
      // capture ceiling. A quarter of the ceiling is seven frames at 30 fps,
      // so a viewer painting once a second was handed eight frames the moment
      // it looked healthy -- and the clock sat oscillating around whatever
      // that step landed on instead of following the viewer (issue #500).
      fps_ = std::min(base_fps_, fps_ + std::max(1, fps_ / 4));
      if (fps_ >= base_fps_) limited_ = false;
    }
    if (pressure_limited_) fps_ = std::min(fps_, pressure_fps_);
  }

  /// Frame acknowledgements from the viewer: how many pictures were sent but
  /// not painted yet. `note_viewer()` learns the same thing from a one-second
  /// paint-rate sample, which is too late to keep the queue short; this is the
  /// per-frame signal, so the host stops adding frames while a viewer is still
  /// painting the previous ones.
  ///
  /// The rule is the same shape as `note_backpressure()`: enter immediately,
  /// step the rate down once per kAckStepMs while the window stays full, and
  /// recover one step only after kAckRecoverMs inside the window. Only the
  /// slowest acknowledged viewer is fed in, and the caller stops calling this
  /// once a viewer's acknowledgment goes stale.
  void note_inflight(int frames_in_flight, uint64_t now_ms) {
    if (frames_in_flight < 0) frames_in_flight = 0;
    if (frames_in_flight >= kAckWindowFrames) {
      // The window is full right now; recovery is measured from here.
      last_ack_ms_ = now_ms;
      if (!ack_limited_ || last_ack_step_ms_ == 0 ||
          now_ms < last_ack_step_ms_ ||
          now_ms - last_ack_step_ms_ >= kAckStepMs) {
        last_ack_step_ms_ = now_ms;
        fps_ = std::max(kMinViewerFps, fps_ / 2);
        if (pressure_limited_) fps_ = std::min(fps_, pressure_fps_);
      }
      ack_limited_ = true;
      ack_fps_ = fps_;
      return;
    }
    if (!ack_limited_) return;
    // One quiet tick is not recovery: the window has to stay clear for
    // kAckRecoverMs, and then the rate climbs one step per kAckRecoverMs.
    if (now_ms < last_ack_ms_ ||
        now_ms - last_ack_ms_ < kAckRecoverMs) {
      return;
    }
    if (now_ms >= last_ack_recover_ms_ &&
        now_ms - last_ack_recover_ms_ < kAckRecoverMs) {
      return;
    }
    last_ack_recover_ms_ = now_ms;
    // Relative to the rate in force, for the same reason as `note_viewer()`:
    // a quarter of the capture ceiling is a seven-frame jump at 30 fps, which
    // hands a viewer painting once a second eight pictures the instant its
    // window clears (issue #500).
    fps_ = std::min(base_fps_, fps_ + std::max(1, fps_ / 4));
    if (pressure_limited_) fps_ = std::min(fps_, pressure_fps_);
    ack_fps_ = fps_;
    if (fps_ >= base_fps_ && !pressure_limited_) {
      ack_limited_ = false;
      ack_fps_ = base_fps_;
    }
  }

  /// Send-queue backlog / per-frame encode pressure from the app-loop send
  /// path (issue #177). Enter immediately at half the capture rate; leave only
  /// after kPressureRecoverMs without pressure. Called from the push-clock
  /// thread with the backlog sampled from each session's transport.
  void note_backpressure(bool pressured, uint64_t now_ms) {
    if (pressured) {
      last_pressure_ms_ = now_ms;
      pressure_fps_ = pressure_cap();
      pressure_limited_ = true;
      fps_ = std::max(kMinFps, std::min(fps_, pressure_fps_));
      return;
    }
    if (!pressure_limited_) return;
    if (now_ms < last_pressure_ms_ ||
        now_ms - last_pressure_ms_ < kPressureRecoverMs) {
      return;
    }
    pressure_limited_ = false;
    fps_ = limited_ ? std::max(kMinFps, base_fps_ / 2) : base_fps_;
  }

  /// Milliseconds between frames at the current rate.
  uint64_t interval_ms() const {
    return static_cast<uint64_t>(1000 / std::max(1, fps_));
  }

 private:
  static int clamp_fps(int fps) {
    return std::clamp(fps, kMinFps, 120);
  }

  /// Half the capture rate, floored at kMinFps: 10 fps -> 5 fps.
  int pressure_cap() const { return std::max(kMinFps, base_fps_ / 2); }

  int base_fps_;
  int fps_;
  /// A viewer pulled the clock below the capture rate; only that viewer's
  /// recovery may put it back, not an unrelated settings change.
  bool limited_ = false;
  /// Send-queue/encode pressure is throttling the tile clock. Kept separate
  /// from `limited_` so viewer recovery does not clear a real backlog.
  bool pressure_limited_ = false;
  int pressure_fps_ = kMinFps;
  uint64_t last_pressure_ms_ = 0;
  /// The slowest viewer is leaving frames unpainted. Kept separate from the
  /// two above for the same reason: only an acknowledgement inside the window
  /// may lift this cap.
  bool ack_limited_ = false;
  int ack_fps_ = kDefaultFps;
  uint64_t last_ack_ms_ = 0;
  uint64_t last_ack_step_ms_ = 0;
  uint64_t last_ack_recover_ms_ = 0;
  bool started_ = false;
  uint64_t last_ms_ = 0;
  uint64_t last_viewer_ms_ = 0;
};

}  // namespace molink
