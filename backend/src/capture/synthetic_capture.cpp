#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "capture/capture.h"
#include "protocol/frame_packet.h"
#include "test_pattern.h"

namespace molink {
namespace {

uint64_t epoch_us() {
  using namespace std::chrono;
  return static_cast<uint64_t>(
      duration_cast<microseconds>(system_clock::now().time_since_epoch())
          .count());
}

/// Fallback source: the animated test pattern, exposed through the same
/// interface as a real display so the rest of the pipeline never branches on
/// where frames came from.
class synthetic_capture : public capture_base {
 public:
  explicit synthetic_capture(const capture_options& options)
      : capture_base(options.fps), options_(options) {
    build_monitors();
  }
  ~synthetic_capture() override { stop(); }

  bool start(std::string& err) override {
    if (running_.load()) return true;

    apply_monitor(current_.load());
    pattern_.tile = 128;

    // Validate the geometry once so start() can report a real error.
    std::vector<uint8_t> probe;
    bool keyframe = false;
    if (!build_test_frame_payload(0, pattern_, probe, keyframe, err)) {
      return false;
    }

    running_.store(true);
    thread_ = std::thread([this] { run(); });
    return true;
  }

  void stop() override {
    running_.store(false);
    if (thread_.joinable()) thread_.join();
  }

  std::string backend() const override { return "synthetic"; }
  bool is_real() const override { return false; }

  std::vector<display_info> displays() const override { return monitors_; }
  int current_display() const override { return current_.load(); }
  display_info current_display_info() const override {
    return monitors_[static_cast<std::size_t>(current_.load())];
  }
  bool select_display(int index) override {
    if (index < 0 || index >= static_cast<int>(monitors_.size())) return false;
    requested_display_.store(index);
    return true;
  }

 private:
  /// Lay out the monitors this source publishes. Every extra monitor is
  /// narrower and shorter than the one before it, which keeps a switch visible
  /// in the frame size and in the welcome list without a display server.
  void build_monitors() {
    int count = options_.synthetic_displays;
    if (count < 1) count = 1;
    if (count > 8) count = 8;
    int x = 0;
    for (int i = 0; i < count; ++i) {
      display_info info;
      info.index = i;
      info.name = "Synthetic " + std::to_string(i + 1);
      info.width = static_cast<uint16_t>(
          std::max<int>(160, static_cast<int>(options_.synthetic_width) - i * 80));
      info.height = static_cast<uint16_t>(
          std::max<int>(120, static_cast<int>(options_.synthetic_height) - i * 40));
      info.x = x;
      info.y = 0;
      info.input_width = info.width;
      info.input_height = info.height;
      info.primary = (i == 0);
      x += info.width;
      monitors_.push_back(info);
    }
    int initial = options_.display_index;
    if (initial < 0 || initial >= count) initial = 0;
    current_.store(initial);
  }

  /// Point the pattern at one of the published monitors.
  void apply_monitor(int index) {
    const display_info& info = monitors_[static_cast<std::size_t>(index)];
    pattern_.width = info.width;
    pattern_.height = info.height;
  }

  void run() {
    auto next = std::chrono::steady_clock::now();
    uint32_t seq = 0;

    // One frame up front so the welcome message and /api/info can report the
    // screen size before any client asks for pixels.
    publish_one(seq++);

    while (running_.load()) {
      if (!active_.load()) {
        std::this_thread::sleep_for(std::chrono::milliseconds(200));
        next = std::chrono::steady_clock::now();
        continue;
      }

      // A viewer asked for another monitor. The size of the picture changes,
      // so the next frame has to be a keyframe: a delta built for the previous
      // monitor would be painted against the wrong canvas.
      const int requested = requested_display_.exchange(-1);
      if (requested >= 0 && requested != current_.load()) {
        current_.store(requested);
        apply_monitor(requested);
        publish_one(seq++, /*force_keyframe=*/true);
        next = std::chrono::steady_clock::now();
      }

      std::vector<uint8_t> payload;
      bool keyframe = false;
      std::string err;
      const uint64_t capture_start_us = epoch_us();
      if (build_test_frame_payload(seq, pattern_, payload, keyframe, err)) {
        const uint64_t capture_done_us = epoch_us();
        auto frame = std::make_shared<captured_frame>();
        frame->seq = seq++;
        frame->ts_us = capture_done_us;
        frame->capture_start_us = capture_start_us;
        frame->capture_done_us = capture_done_us;
        // The synthetic source has no separate grab and encode: the pattern
        // build is both. Report it as the encode so the latency line has a
        // number for a host running on the test source.
        frame->encode_start_us = capture_start_us;
        frame->encode_end_us = capture_done_us;
        frame->trigger = capture_trigger::timer;
        frame->trigger_us = capture_start_us;
        frame->keyframe = keyframe;
        frame->width = pattern_.width;
        frame->height = pattern_.height;
        frame->tile_w = pattern_.tile;
        frame->tile_h = pattern_.tile;
        frame->codec = static_cast<uint8_t>(protocol::codec::bgra);
        frame->payload = std::move(payload);
        publish(std::move(frame));
      }

      next += std::chrono::milliseconds(1000 / std::max(1, target_fps()));
      const auto now = std::chrono::steady_clock::now();
      if (next < now) next = now;
      std::this_thread::sleep_until(next);
    }
  }

  void publish_one(uint32_t seq, bool force_keyframe = false) {
    std::vector<uint8_t> payload;
    bool keyframe = false;
    std::string err;
    const uint64_t capture_start_us = epoch_us();
    if (!build_test_frame_payload(seq, pattern_, payload, keyframe, err,
                                  force_keyframe)) {
      return;
    }
    const uint64_t capture_done_us = epoch_us();
    auto frame = std::make_shared<captured_frame>();
    frame->seq = seq;
    frame->ts_us = capture_done_us;
    frame->capture_start_us = capture_start_us;
    frame->capture_done_us = capture_done_us;
    frame->encode_start_us = capture_start_us;
    frame->encode_end_us = capture_done_us;
    frame->trigger = capture_trigger::initial;
    frame->trigger_us = capture_start_us;
    frame->keyframe = keyframe;
    frame->width = pattern_.width;
    frame->height = pattern_.height;
    frame->tile_w = pattern_.tile;
    frame->tile_h = pattern_.tile;
    frame->codec = static_cast<uint8_t>(protocol::codec::bgra);
    frame->payload = std::move(payload);
    publish(std::move(frame));
  }

  capture_options options_;
  test_pattern_options pattern_;
  /// Published monitors; fixed at construction, so the reader side needs no
  /// lock. Only the pattern size and the current index move at runtime.
  std::vector<display_info> monitors_;
  std::atomic<int> current_{0};
  std::atomic<int> requested_display_{-1};
  std::thread thread_;
};

}  // namespace

std::unique_ptr<capture_source> make_synthetic_capture(
    const capture_options& options) {
  return std::unique_ptr<capture_source>(new synthetic_capture(options));
}

}  // namespace molink
