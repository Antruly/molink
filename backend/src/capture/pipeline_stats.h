#pragma once

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <mutex>
#include <string>
#include <vector>

namespace molink {

/// Why the capture thread produced a frame. Kept small and wire-independent:
/// it exists for the `video.pipeline` diagnostic, not for the protocol.
enum class capture_trigger : uint8_t {
  initial = 0,  ///< startup / first frame after a switch
  timer,        ///< the safety tick fired
  change,       ///< the desktop reported damage (X11) or a new frame (DXGI)
  input,        ///< input arrived and asked for a fresh picture
  keyframe,     ///< a viewer or the periodic refresh asked for a keyframe
  stream,       ///< the low-delay stream keeps a steady cadence
  count,
};

const char* capture_trigger_name(capture_trigger trigger);

/// Epoch microseconds. The diagnostic compares the capture and send clocks,
/// which live on different threads but share the wall clock; both the packet
/// timestamp and the history use this base.
inline uint64_t pipeline_now_us() {
  return static_cast<uint64_t>(
      std::chrono::duration_cast<std::chrono::microseconds>(
          std::chrono::system_clock::now().time_since_epoch())
          .count());
}

/// The summarised window written as the `video.pipeline` line. Percentiles
/// are nearest-rank over every sample in the window (not an estimate).
struct pipeline_snapshot {
  uint64_t captured = 0;
  uint64_t encoded = 0;
  uint64_t sent = 0;
  uint64_t dropped = 0;
  /// Highest number of captured-but-not-yet-sent frames seen during the
  /// window, across all sessions.
  uint64_t queue_depth = 0;
  uint64_t age_p95_us = 0;
  uint64_t encode_p95_us = 0;
  /// Time from the trigger (damage event, timer deadline, input arrival) to
  /// the start of the grab.
  uint64_t trigger_delay_p95_us = 0;
  /// Time spent inside the backend's own screen read, over every grab the
  /// backend took in the window -- including samples that found no changed
  /// tile and published nothing. Backends that sample on a timer (X11 after
  /// the damage subscription was removed, issue #628) pay this cost on every
  /// slot, so it is the number that says what the timer costs. 0 when the
  /// backend does not measure it.
  uint64_t grab_p95_us = 0;
  uint64_t grab_max_us = 0;
  uint64_t grabs = 0;
  /// Wall-clock age of the newest published frame at the moment this window
  /// was taken: how long the desktop has been unchanged. 0 means no frame has
  /// been published yet (startup, or no viewer has asked for a picture).
  ///
  /// On its own a growing value is normal -- a still desktop produces no
  /// frames. What it separates is "nothing changed" from "the capture thread
  /// stopped": combined with `since_read_us` below, a host that keeps reading
  /// the screen (and skipping slots on X11) while `since_frame_us` grows is
  /// idle, a host where both grow has a stuck loop.
  uint64_t since_frame_us = 0;
  /// Wall-clock age of the last screen read the backend attempted, counting
  /// both reads that published a frame and slots it ruled out before reading
  /// anything. 0 when the backend never sampled.
  uint64_t since_read_us = 0;
  /// Whether @ref since_read_us describes a real read. An age of 0 is
  /// ambiguous by itself -- a read that just happened and a backend that never
  /// sampled look identical -- so liveness needs this bit to answer.
  bool sampled = false;

  /// Sampling slots the backend ruled out before reading the screen because
  /// the server reported no change (X11 with the damage watch). Together with
  /// `grabs` it says how much of the timer the backend still pays for: a
  /// still desktop should show skips far above grabs, and backends that can
  /// not answer the question report 0.
  uint64_t grab_skips = 0;
  /// Time from the last input event to the start of the grab, for captures
  /// that happened while the viewer was active (at most 1 s after input).
  uint64_t input_delay_p95_us = 0;
  uint64_t window_us = 0;
  uint64_t bytes = 0;
  double kbps = 0.0;
  uint64_t triggers[static_cast<std::size_t>(capture_trigger::count)] = {};
};

/// Nearest-rank percentile. `samples` is copied and sorted; pass an empty
/// vector and the result is 0.
uint64_t percentile95(std::vector<uint64_t> samples);

/// What the two liveness ages mean when read together. The host reports the
/// name in `/api/stats` and in the `video.pipeline` line, so a panel, an
/// operator reading the log and the acceptance suite all apply the same
/// thresholds instead of each inventing their own from two numbers.
enum class capture_liveness : uint8_t {
  unknown = 0,  ///< no screen read has been recorded since startup
  live,         ///< frames are still being published
  idle,         ///< reads continue, the desktop simply is not changing
  paused,       ///< nobody is watching, so the capture thread sleeps
  stalled,      ///< a viewer wants pixels but the reads stopped
  count,
};

/// A healthy loop with a viewer samples at least once a second (X11's static
/// floor is 1 Hz), so five seconds without a read is no longer "nothing
/// changed" -- the loop itself stopped. Kept well above the floor so a slow
/// grab or a busy scheduler cannot fake a stall.
inline constexpr uint64_t kCaptureStallReadUs = 5'000'000;
/// Frame age that separates "a picture just went out" from a still desktop.
inline constexpr uint64_t kCaptureIdleFrameUs = 2'000'000;

const char* capture_liveness_name(capture_liveness state);

/// Classify the ages a snapshot carries. @p sampled is whether the backend
/// ever read the screen (0 is also the age of a read that just happened), and
/// @p watching is whether the host currently expects reads -- the capture
/// thread sleeps when nobody watches, so a long age there is by design rather
/// than a stall. Order matters: paused outranks everything (no reader exists),
/// a stall outranks idle (a stale read is the reason idle is idle).
capture_liveness classify_capture_liveness(bool sampled,
                                           uint64_t since_read_us,
                                           uint64_t since_frame_us,
                                           bool watching);

/// The once-a-second `capture-stats` text every authenticated viewer receives.
/// It carries the same verdict `/api/stats` and the `video.pipeline` line
/// print, because a viewer cannot poll the host's stats page and a frozen
/// picture needs a reason it can act on. Built here rather than in the session
/// loop so the field set has one definition and a test.
std::string capture_stats_message(double fps, int target_fps, double build_ms,
                                  bool active, capture_liveness state);

/// Collects one capture/send window. Thread-safe: capture publishes, the
/// session thread records sends and queue depth, and the supervisor takes the
/// summary. The clock is injected so the window boundary and ages are
/// deterministic in tests.
class pipeline_monitor {
 public:
  using clock_fn = std::function<uint64_t()>;

  explicit pipeline_monitor(clock_fn clock = {}, uint64_t window_us = 2000000)
      : clock_(std::move(clock)),
        window_us_(window_us == 0 ? 2000000 : window_us) {}

  /// One published frame: trigger info plus the capture/encode timestamps.
  /// Zero timestamps mean "not measured by this backend" and are skipped.
  void note_capture(capture_trigger trigger, uint64_t trigger_us,
                    uint64_t capture_start_us, uint64_t capture_done_us,
                    uint64_t encode_start_us, uint64_t encode_end_us,
                    uint64_t input_delay_us);
  /// One backend grab, whether or not it produced a frame. @p grab_us is the
  /// wall time the screen read took; 0 means the backend did not measure it
  /// and adds no sample.
  void note_grab(uint64_t grab_us);
  /// One sampling slot the backend skipped before reading the screen because
  /// the server said nothing changed.
  void note_grab_skip();
  /// The capture thread resumed sampling (a viewer attached). Restarts the
  /// read-age clock without counting a read: the ages describe an interval
  /// the loop was running, and the pause before it is not part of that.
  void note_sampling_resumed();
  /// One packet handed to a transport. @p capture_done_us stamps the picture
  /// it carries, so the age is the time the viewer's copy spent in the host.
  void note_sent(uint64_t capture_done_us, uint64_t bytes);
  /// Additional bytes for a picture whose first packet was already counted
  /// (the split tile+AV1 mode).
  void note_sent_bytes(uint64_t bytes);
  /// Frames this session skipped because a newer capture was already there.
  void note_dropped(uint64_t frames);
  /// The newest capture sequence and the sequence this session is up to.
  void note_send_state(uint64_t sent_seq, uint64_t latest_seq);

  /// True when a window boundary has passed at the injected clock.
  bool due() const;
  /// Returns the completed window and starts a new one at the current time.
  pipeline_snapshot take();
  /// The window so far, without resetting it.
  pipeline_snapshot peek() const;

  uint64_t window_us() const { return window_us_; }

  /// Bound on stored samples per metric. A 2 s window holds a few hundred
  /// samples even with several viewers; if a pathological rate exceeds this,
  /// every other sample is discarded, which preserves the distribution.
  static constexpr std::size_t kMaxSamples = 4096;

 private:
  uint64_t now_us() const;
  /// Caller holds mutex_.
  bool due_locked(uint64_t now) const;
  pipeline_snapshot take_locked(uint64_t now);
  static void add_sample(std::vector<uint64_t>& samples, uint64_t value);

  clock_fn clock_;
  uint64_t window_us_;
  mutable std::mutex mutex_;
  uint64_t window_start_us_ = 0;
  bool started_ = false;
  uint64_t captured_ = 0;
  uint64_t encoded_ = 0;
  uint64_t sent_ = 0;
  uint64_t dropped_ = 0;
  uint64_t queue_depth_ = 0;
  uint64_t bytes_ = 0;
  uint64_t grabs_ = 0;
  uint64_t grab_max_us_ = 0;
  uint64_t grab_skips_ = 0;
  /// Absolute wall-clock stamps of the newest published frame and the newest
  /// screen read (frame or skip). They survive window boundaries so the age a
  /// snapshot reports is measured from the real last event, not from the start
  /// of the window.
  uint64_t last_frame_us_ = 0;
  uint64_t last_read_us_ = 0;
  uint64_t triggers_[static_cast<std::size_t>(capture_trigger::count)] = {};
  std::vector<uint64_t> ages_us_;
  std::vector<uint64_t> encode_us_;
  std::vector<uint64_t> trigger_delays_us_;
  std::vector<uint64_t> input_delays_us_;
  std::vector<uint64_t> grab_us_;
};

/// The process-wide monitor. Created on first use with the wall clock.
pipeline_monitor& video_pipeline();

}  // namespace molink
