#include "capture/pipeline_stats.h"

#include <algorithm>
#include <cstdio>
#include <utility>

namespace molink {

const char* capture_trigger_name(capture_trigger trigger) {
  switch (trigger) {
    case capture_trigger::initial:
      return "initial";
    case capture_trigger::timer:
      return "timer";
    case capture_trigger::change:
      return "change";
    case capture_trigger::input:
      return "input";
    case capture_trigger::keyframe:
      return "keyframe";
    case capture_trigger::stream:
      return "stream";
    case capture_trigger::count:
      break;
  }
  return "other";
}

uint64_t percentile95(std::vector<uint64_t> samples) {
  if (samples.empty()) return 0;
  std::sort(samples.begin(), samples.end());
  // Nearest-rank: the sample at ceil(0.95 * n), clamped to the last index.
  std::size_t rank =
      static_cast<std::size_t>((samples.size() * 95 + 99) / 100);
  if (rank == 0) rank = 1;
  if (rank > samples.size()) rank = samples.size();
  return samples[rank - 1];
}

const char* capture_liveness_name(capture_liveness state) {
  switch (state) {
    case capture_liveness::unknown:
      return "unknown";
    case capture_liveness::live:
      return "live";
    case capture_liveness::idle:
      return "idle";
    case capture_liveness::paused:
      return "paused";
    case capture_liveness::stalled:
      return "stalled";
    case capture_liveness::count:
      break;
  }
  return "unknown";
}

capture_liveness classify_capture_liveness(bool sampled,
                                           uint64_t since_read_us,
                                           uint64_t since_frame_us,
                                           bool watching) {
  // Nobody is watching, so the thread is asleep on purpose: a long age here
  // says nothing about the capture loop.
  if (!watching) return capture_liveness::paused;
  // The first read has not happened yet; this is startup, not a stall.
  if (!sampled) return capture_liveness::unknown;
  if (since_read_us >= kCaptureStallReadUs) return capture_liveness::stalled;
  if (since_frame_us >= kCaptureIdleFrameUs) return capture_liveness::idle;
  return capture_liveness::live;
}

std::string capture_stats_message(double fps, int target_fps, double build_ms,
                                  bool active, capture_liveness state) {
  // Fixed shape, one decimal for the rates: the page, the native shell and the
  // probes all parse the same fields, and `state` is a closed set of names.
  char text[192] = {};
  std::snprintf(text, sizeof(text),
                "{\"type\":\"capture-stats\",\"fps\":%.1f,"
                "\"target_fps\":%d,\"build_ms\":%.1f,"
                "\"active\":%s,\"state\":\"%s\"}",
                fps, target_fps, build_ms, active ? "true" : "false",
                capture_liveness_name(state));
  return std::string(text);
}

void pipeline_monitor::add_sample(std::vector<uint64_t>& samples,
                                  uint64_t value) {
  if (samples.size() < kMaxSamples) {
    samples.push_back(value);
    return;
  }
  // Keep the distribution bounded without a windowed reservoir: drop every
  // other sample once, which halves the stored count and leaves the shape.
  std::size_t write = 0;
  for (std::size_t read = 0; read < samples.size(); read += 2) {
    samples[write++] = samples[read];
  }
  samples.resize(write);
  samples.push_back(value);
}

uint64_t pipeline_monitor::now_us() const {
  return clock_ ? clock_() : pipeline_now_us();
}

void pipeline_monitor::note_capture(capture_trigger trigger,
                                    uint64_t trigger_us,
                                    uint64_t capture_start_us,
                                    uint64_t capture_done_us,
                                    uint64_t encode_start_us,
                                    uint64_t encode_end_us,
                                    uint64_t input_delay_us) {
  std::lock_guard<std::mutex> lock(mutex_);
  if (!started_) {
    started_ = true;
    window_start_us_ = now_us();
  }
  ++captured_;
  last_frame_us_ = now_us();
  // Publishing a frame means the screen was read, so the read age can never
  // be older than the frame age on a backend that reports both.
  last_read_us_ = last_frame_us_;
  const std::size_t index = static_cast<std::size_t>(trigger);
  if (index < static_cast<std::size_t>(capture_trigger::count)) {
    ++triggers_[index];
  }
  if (trigger_us > 0 && capture_start_us >= trigger_us) {
    add_sample(trigger_delays_us_, capture_start_us - trigger_us);
  }
  if (capture_done_us > 0 && encode_end_us >= encode_start_us) {
    ++encoded_;
    add_sample(encode_us_, encode_end_us - encode_start_us);
  }
  if (input_delay_us > 0) add_sample(input_delays_us_, input_delay_us);
}

void pipeline_monitor::note_grab(uint64_t grab_us) {
  std::lock_guard<std::mutex> lock(mutex_);
  if (!started_) {
    started_ = true;
    window_start_us_ = now_us();
  }
  // A call means the backend read the screen, even when it does not time the
  // read: the liveness stamp is taken either way, only the cost sample needs a
  // duration.
  last_read_us_ = now_us();
  if (grab_us == 0) return;
  ++grabs_;
  if (grab_us > grab_max_us_) grab_max_us_ = grab_us;
  add_sample(grab_us_, grab_us);
}

void pipeline_monitor::note_grab_skip() {
  std::lock_guard<std::mutex> lock(mutex_);
  if (!started_) {
    started_ = true;
    window_start_us_ = now_us();
  }
  last_read_us_ = now_us();
  ++grab_skips_;
}

void pipeline_monitor::note_sampling_resumed() {
  std::lock_guard<std::mutex> lock(mutex_);
  const uint64_t now = now_us();
  if (!started_) {
    started_ = true;
    window_start_us_ = now;
  }
  // Only the read clock restarts: the frame age still describes the picture
  // the viewer is about to receive (or the lack of one), and no counter is
  // touched because no read happened.
  last_read_us_ = now;
}

void pipeline_monitor::note_sent(uint64_t capture_done_us, uint64_t bytes) {
  std::lock_guard<std::mutex> lock(mutex_);
  if (!started_) {
    started_ = true;
    window_start_us_ = now_us();
  }
  ++sent_;
  bytes_ += bytes;
  const uint64_t now = now_us();
  if (capture_done_us > 0 && now >= capture_done_us) {
    add_sample(ages_us_, now - capture_done_us);
  }
}

void pipeline_monitor::note_sent_bytes(uint64_t bytes) {
  std::lock_guard<std::mutex> lock(mutex_);
  bytes_ += bytes;
}

void pipeline_monitor::note_dropped(uint64_t frames) {
  std::lock_guard<std::mutex> lock(mutex_);
  dropped_ += frames;
}

void pipeline_monitor::note_send_state(uint64_t sent_seq, uint64_t latest_seq) {
  std::lock_guard<std::mutex> lock(mutex_);
  if (latest_seq > sent_seq) {
    queue_depth_ = (std::max)(queue_depth_, latest_seq - sent_seq);
  }
}

bool pipeline_monitor::due_locked(uint64_t now) const {
  if (!started_) return false;
  return now >= window_start_us_ && now - window_start_us_ >= window_us_;
}

bool pipeline_monitor::due() const {
  std::lock_guard<std::mutex> lock(mutex_);
  return due_locked(now_us());
}

pipeline_snapshot pipeline_monitor::take_locked(uint64_t now) {
  pipeline_snapshot out;
  out.captured = captured_;
  out.encoded = encoded_;
  out.sent = sent_;
  out.dropped = dropped_;
  out.queue_depth = queue_depth_;
  out.bytes = bytes_;
  out.age_p95_us = percentile95(std::move(ages_us_));
  out.encode_p95_us = percentile95(std::move(encode_us_));
  out.trigger_delay_p95_us = percentile95(std::move(trigger_delays_us_));
  out.input_delay_p95_us = percentile95(std::move(input_delays_us_));
  out.grabs = grabs_;
  out.grab_max_us = grab_max_us_;
  out.grab_skips = grab_skips_;
  out.grab_p95_us = percentile95(std::move(grab_us_));
  for (std::size_t i = 0;
       i < static_cast<std::size_t>(capture_trigger::count); ++i) {
    out.triggers[i] = triggers_[i];
  }
  // Absolute ages, not per-window: they keep counting across boundaries so
  // the number answers "how long ago", not "how far into this window".
  if (last_frame_us_ > 0 && now >= last_frame_us_) {
    out.since_frame_us = now - last_frame_us_;
  }
  if (last_read_us_ > 0 && now >= last_read_us_) {
    out.since_read_us = now - last_read_us_;
  }
  out.sampled = last_read_us_ > 0;
  out.window_us = started_ && now >= window_start_us_
                      ? now - window_start_us_
                      : window_us_;
  const double seconds = out.window_us > 0
                             ? static_cast<double>(out.window_us) / 1000000.0
                             : 0.0;
  out.kbps = seconds > 0.0 ? static_cast<double>(bytes_) * 8.0 / seconds / 1000.0
                           : 0.0;

  captured_ = 0;
  encoded_ = 0;
  sent_ = 0;
  dropped_ = 0;
  queue_depth_ = 0;
  bytes_ = 0;
  grabs_ = 0;
  grab_max_us_ = 0;
  grab_skips_ = 0;
  for (uint64_t& count : triggers_) count = 0;
  ages_us_.clear();
  encode_us_.clear();
  trigger_delays_us_.clear();
  input_delays_us_.clear();
  grab_us_.clear();
  started_ = true;
  window_start_us_ = now;
  return out;
}

pipeline_snapshot pipeline_monitor::take() {
  std::lock_guard<std::mutex> lock(mutex_);
  return take_locked(now_us());
}

pipeline_snapshot pipeline_monitor::peek() const {
  std::lock_guard<std::mutex> lock(mutex_);
  pipeline_snapshot out;
  out.captured = captured_;
  out.encoded = encoded_;
  out.sent = sent_;
  out.dropped = dropped_;
  out.queue_depth = queue_depth_;
  out.bytes = bytes_;
  out.age_p95_us = percentile95(ages_us_);
  out.encode_p95_us = percentile95(encode_us_);
  out.trigger_delay_p95_us = percentile95(trigger_delays_us_);
  out.input_delay_p95_us = percentile95(input_delays_us_);
  out.grabs = grabs_;
  out.grab_max_us = grab_max_us_;
  out.grab_skips = grab_skips_;
  out.grab_p95_us = percentile95(grab_us_);
  for (std::size_t i = 0;
       i < static_cast<std::size_t>(capture_trigger::count); ++i) {
    out.triggers[i] = triggers_[i];
  }
  const uint64_t now = now_us();
  if (last_frame_us_ > 0 && now >= last_frame_us_) {
    out.since_frame_us = now - last_frame_us_;
  }
  if (last_read_us_ > 0 && now >= last_read_us_) {
    out.since_read_us = now - last_read_us_;
  }
  out.sampled = last_read_us_ > 0;
  out.window_us = started_ && now >= window_start_us_
                      ? now - window_start_us_
                      : window_us_;
  const double seconds = out.window_us > 0
                             ? static_cast<double>(out.window_us) / 1000000.0
                             : 0.0;
  out.kbps = seconds > 0.0
                 ? static_cast<double>(bytes_) * 8.0 / seconds / 1000.0
                 : 0.0;
  return out;
}

pipeline_monitor& video_pipeline() {
  static pipeline_monitor monitor;
  return monitor;
}

}  // namespace molink
