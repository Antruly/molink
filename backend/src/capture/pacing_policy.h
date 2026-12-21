#pragma once

#include <algorithm>
#include <cstdint>
#include <deque>
#include <mutex>
#include <vector>

namespace molink {

/// The sampling -> encoding queue behaves like a capacitor: samples arrive at
/// the captured frame rate and the encoder takes them at its own rate. The
/// encoder picks a frame `depth` samples behind the newest one so a small
/// backlog absorbs jitter without ever going empty.
inline constexpr int kPacingInitialDepth = 3;
inline constexpr int kPacingMinDepth = 0;
inline constexpr int kPacingMaxDepth = 5;
/// Frames older than this are only dropped; the newest one always survives.
inline constexpr uint64_t kPacingMaxAgeUs = 1000000ULL;
/// Minimum time between two depth moves, so depth cannot oscillate 0 <-> 1.
inline constexpr uint64_t kPacingDepthDwellMs = 200;
/// Encoding slower than incoming samples for this ratio moves depth toward 0
/// (newest); comfortably faster moves depth back toward 3..5.
inline constexpr double kPacingSlowRatio = 1.15;
inline constexpr double kPacingFastRatio = 0.80;
/// Queue pressure closed loop: a queue that stays deeper than this lowers the
/// sampling rate (down to half); a queue that stays short recovers it.
inline constexpr int kPacingPressureQueue = 8;
inline constexpr double kPacingMinScale = 0.5;

enum class pacing_pick_status {
  none,   ///< nothing new sampled yet (idle, heartbeat handles the peer)
  wait,   ///< new sample exists but not at the waterline yet; wait, never
          ///< re-encode the last frame
  ready,  ///< `index` may be encoded and dropped from the queue
};

struct pacing_pick {
  pacing_pick_status status = pacing_pick_status::none;
  int index = -1;
  uint64_t seq = 0;
  int depth = kPacingInitialDepth;
  int queue_size = 0;
  uint64_t age_us = 0;
  bool forced_latest = false;
};

struct capture_pacing_stats {
  int depth = kPacingInitialDepth;
  int queue_size = 0;
  uint64_t picked_age_us = 0;
  uint64_t encode_us = 0;
  double sampled_fps = 0.0;
  double encoded_fps = 0.0;
  bool forced_latest = false;
};

/// Adaptive waterline between a sampler and an encoder.
///
/// Pure state, fed with sample/encode timestamps so the depth rules can be
/// unit-tested without threads or a real encoder. Queue storage stays with the
/// caller; this only answers which queued index to encode next.
class capture_pacing_policy {
 public:
  capture_pacing_policy() = default;

  void reset(int target_fps = 15) {
    std::lock_guard<std::mutex> lock(mutex_);
    target_fps_ = target_fps < 1 ? 1 : target_fps;
    depth_ = kPacingInitialDepth;
    depth_changed_ms_ = 0;
    last_sample_us_ = 0;
    sample_interval_ema_us_ = 0.0;
    encode_ema_us_ = 0.0;
    last_encode_us_ = 0;
    last_pick_us_ = 0;
    last_picked_age_us_ = 0;
    last_queue_size_ = 0;
    last_forced_latest_ = false;
    sample_times_.clear();
    encode_times_.clear();
    scale_ = 1.0;
    pressure_since_ms_ = 0;
    spare_since_ms_ = 0;
    last_scale_ms_ = 0;
  }

  void set_target_fps(int fps) {
    std::lock_guard<std::mutex> lock(mutex_);
    target_fps_ = fps < 1 ? 1 : fps;
  }

  /// Records one sampled frame (epoch microseconds, newest last).
  void note_sample(uint64_t ts_us) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (last_sample_us_ != 0 && ts_us > last_sample_us_) {
      const double delta = static_cast<double>(ts_us - last_sample_us_);
      sample_interval_ema_us_ = sample_interval_ema_us_ <= 0.0
                                    ? delta
                                    : sample_interval_ema_us_ * 0.8 + delta * 0.2;
    }
    last_sample_us_ = ts_us;
    sample_times_.push_back(ts_us);
    prune_window(sample_times_, ts_us);
  }

  /// Chooses a sample from `seqs`/`timestamps_us` (parallel, oldest first).
  /// `last_picked_seq` is the sequence last encoded, or -1.
  ///
  /// Rules:
  ///  * pick the newest sample `depth` back; never encode a sample twice;
  ///  * if there are not enough unseen samples to reach the waterline, wait
  ///    (encoder has spare capacity) instead of re-encoding the latest one;
  ///  * a selected frame older than 1 s, or unseen backlog older than 1 s,
  ///    drops the older samples and takes the newest frame;
  ///  * depth moves by one toward 0 when encoding is slower than sampling and
  ///    back toward 5 when it is comfortably faster, at most once per dwell.
  pacing_pick pick(const std::vector<uint64_t>& seqs,
                   const std::vector<uint64_t>& timestamps_us,
                   int64_t last_picked_seq, uint64_t now_us) {
    std::lock_guard<std::mutex> lock(mutex_);
    pacing_pick out;
    out.depth = depth_;
    if (timestamps_us.empty() || seqs.size() != timestamps_us.size()) {
      out.status = pacing_pick_status::none;
      last_queue_size_ = 0;
      return out;
    }
    const auto count = timestamps_us.size();
    out.queue_size = static_cast<int>(count);
    last_queue_size_ = out.queue_size;

    // First sample the caller has not encoded yet.
    std::size_t first_new = 0;
    if (last_picked_seq >= 0) {
      const int64_t wanted = last_picked_seq;
      first_new = static_cast<std::size_t>(
          std::upper_bound(seqs.begin(), seqs.end(), wanted) - seqs.begin());
    }
    if (first_new >= count) {
      // Encoder caught up with the sampler: wait for the next sample rather
      // than spinning on the same frame.
      out.status = pacing_pick_status::none;
      note_spare_capacity_locked(now_us);
      return out;
    }

    const uint64_t now_ms = now_us / 1000;
    if (depth_changed_ms_ == 0) depth_changed_ms_ = now_ms;
    const std::size_t newest = count - 1;
    const uint64_t oldest_unseen_age =
        now_us > timestamps_us[first_new] ? now_us - timestamps_us[first_new] : 0;
    const bool stalled = last_pick_us_ != 0 && now_us > last_pick_us_ &&
                         now_us - last_pick_us_ > kPacingMaxAgeUs;

    std::size_t index = newest;
    bool forced = false;
    if (stalled || oldest_unseen_age > kPacingMaxAgeUs) {
      // Backlog expired (or the encoder itself stalled): discard the old
      // samples but never the newest one.
      forced = true;
    } else {
      const int target = static_cast<int>(newest) - depth_;
      if (target < 0 || static_cast<std::size_t>(target) < first_new) {
        // New samples exist but the waterline is not filled yet. Waiting is
        // what keeps the encoder at the sampling cadence when it is faster.
        out.status = pacing_pick_status::wait;
        out.depth = depth_;
        note_spare_capacity_locked(now_us);
        return out;
      }
      index = static_cast<std::size_t>(target);
      const uint64_t age = now_us > timestamps_us[index]
                               ? now_us - timestamps_us[index]
                               : 0;
      if (age > kPacingMaxAgeUs) {
        forced = true;
        index = newest;
      }
    }

    if (forced) {
      // Dropping the backlog resets the waterline to the newest frame; depth
      // climbs back lazily while the encoder has spare capacity.
      depth_ = kPacingMinDepth;
      depth_changed_ms_ = now_us / 1000;
    }

    const uint64_t age = now_us > timestamps_us[index]
                             ? now_us - timestamps_us[index]
                             : 0;
    out.status = pacing_pick_status::ready;
    out.index = static_cast<int>(index);
    out.seq = seqs[index];
    out.depth = depth_;
    out.age_us = age;
    out.forced_latest = forced;

    last_picked_age_us_ = age;
    last_forced_latest_ = forced;
    last_pick_us_ = now_us;
    encode_times_.push_back(now_us);
    prune_window(encode_times_, now_us);
    return out;
  }

  /// Feedback after one encode finished (including any simulated encoder
  /// cost). Moves depth at most once per dwell and drives the sampling-rate
  /// closed loop.
  void note_encode_done(uint64_t encode_us, uint64_t now_us) {
    std::lock_guard<std::mutex> lock(mutex_);
    last_encode_us_ = encode_us;
    encode_ema_us_ = encode_ema_us_ <= 0.0
                         ? static_cast<double>(encode_us)
                         : encode_ema_us_ * 0.75 +
                               static_cast<double>(encode_us) * 0.25;
    const double interval = sample_interval_locked();
    const uint64_t now_ms = now_us / 1000;
    if (depth_changed_ms_ == 0) depth_changed_ms_ = now_ms;
    const bool slow = encode_ema_us_ > interval * kPacingSlowRatio ||
                      last_queue_size_ > kPacingMaxDepth + 2;
    const bool fast = encode_ema_us_ < interval * kPacingFastRatio;
    if (slow) {
      spare_since_ms_ = 0;
    } else if (fast) {
      pressure_since_ms_ = 0;
    }
    if (now_ms >= depth_changed_ms_ &&
        now_ms - depth_changed_ms_ >= kPacingDepthDwellMs) {
      if (slow && depth_ > kPacingMinDepth) {
        --depth_;
        depth_changed_ms_ = now_ms;
      } else if (fast && depth_ < kPacingMaxDepth) {
        ++depth_;
        depth_changed_ms_ = now_ms;
      }
    }

    // Closed loop on the sampling rate: a queue that keeps growing lowers the
    // sampling target; a short queue with a fast encoder recovers it.
    if (last_queue_size_ > kPacingPressureQueue) {
      spare_since_ms_ = 0;
      if (pressure_since_ms_ == 0) pressure_since_ms_ = now_ms;
      if (now_ms - pressure_since_ms_ >= 1000 &&
          now_ms >= last_scale_ms_ && now_ms - last_scale_ms_ >= 1000) {
        scale_ = (std::max)(kPacingMinScale, scale_ * 0.9);
        last_scale_ms_ = now_ms;
        pressure_since_ms_ = now_ms;
      }
    } else if (last_queue_size_ <= depth_ + 1 && fast) {
      pressure_since_ms_ = 0;
      if (spare_since_ms_ == 0) spare_since_ms_ = now_ms;
      if (now_ms - spare_since_ms_ >= 2000 &&
          now_ms >= last_scale_ms_ && now_ms - last_scale_ms_ >= 2000 &&
          scale_ < 1.0) {
        scale_ = (std::min)(1.0, scale_ + 0.1);
        last_scale_ms_ = now_ms;
        spare_since_ms_ = now_ms;
      }
    } else {
      pressure_since_ms_ = 0;
      spare_since_ms_ = 0;
    }
  }

  double sampling_scale() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return scale_;
  }

  int depth() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return depth_;
  }

  capture_pacing_stats snapshot(uint64_t now_us) const {
    std::lock_guard<std::mutex> lock(mutex_);
    capture_pacing_stats out;
    out.depth = depth_;
    out.queue_size = last_queue_size_;
    out.picked_age_us = last_picked_age_us_;
    out.encode_us = last_encode_us_;
    out.forced_latest = last_forced_latest_;
    out.sampled_fps = window_fps(sample_times_, now_us);
    out.encoded_fps = window_fps(encode_times_, now_us);
    return out;
  }

 private:
  double sample_interval_locked() const {
    if (sample_interval_ema_us_ > 0.0) return sample_interval_ema_us_;
    return 1000000.0 / static_cast<double>((std::max)(1, target_fps_));
  }

  static void prune_window(std::deque<uint64_t>& times, uint64_t now_us) {
    const uint64_t cutoff = now_us > 1000000ULL ? now_us - 1000000ULL : 0;
    while (!times.empty() && times.front() < cutoff) times.pop_front();
  }

  static double window_fps(const std::deque<uint64_t>& times,
                           uint64_t now_us) {
    if (times.empty()) return 0.0;
    if (times.size() == 1) return 1.0;
    // Count over the span the samples actually cover, capped at one second,
    // so a slow warm-up does not read as an artificially high rate. A full
    // deque covers ~1 s and the span is 1 s.
    const uint64_t oldest = times.front();
    const uint64_t newest = times.back();
    uint64_t span = 0;
    if (now_us > newest && now_us - newest < 1000000ULL) {
      span = now_us - oldest;
    } else if (newest > oldest) {
      span = newest - oldest;
    }
    if (span == 0) return static_cast<double>(times.size());
    if (span > 1000000ULL) span = 1000000ULL;
    return static_cast<double>(times.size() - 1) * 1000000.0 /
           static_cast<double>(span);
  }

  void note_spare_capacity_locked(uint64_t now_us) {
    if (encode_ema_us_ <= 0.0) return;
    const double interval = sample_interval_locked();
    if (encode_ema_us_ >= interval * kPacingFastRatio) return;
    const uint64_t now_ms = now_us / 1000;
    if (now_ms >= depth_changed_ms_ &&
        now_ms - depth_changed_ms_ >= kPacingDepthDwellMs &&
        depth_ < kPacingMaxDepth) {
      ++depth_;
      depth_changed_ms_ = now_ms;
    }
  }

  mutable std::mutex mutex_;
  int target_fps_ = 15;
  int depth_ = kPacingInitialDepth;
  uint64_t depth_changed_ms_ = 0;
  uint64_t last_sample_us_ = 0;
  double sample_interval_ema_us_ = 0.0;
  double encode_ema_us_ = 0.0;
  uint64_t last_encode_us_ = 0;
  uint64_t last_pick_us_ = 0;
  uint64_t last_picked_age_us_ = 0;
  int last_queue_size_ = 0;
  bool last_forced_latest_ = false;
  std::deque<uint64_t> sample_times_;
  std::deque<uint64_t> encode_times_;
  double scale_ = 1.0;
  uint64_t pressure_since_ms_ = 0;
  uint64_t spare_since_ms_ = 0;
  uint64_t last_scale_ms_ = 0;
};

}  // namespace molink
