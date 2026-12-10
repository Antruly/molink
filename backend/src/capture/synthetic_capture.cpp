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
#include "capture/frame_encode.h"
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
///
/// It renders one BGRA picture per tick and then goes through the same
/// `build_changed_tiles` + `encode_capture_frame` path as the Windows and X11
/// backends, including `stream_for_frame`. A source that only built a tile
/// payload could never exercise the video stream: the mode switch, the
/// encoder ladder and every viewer-side decoder stayed untested on a machine
/// without a display, which is exactly where the automated runs happen.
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

    // Validate the geometry once so start() can report a real error.
    std::vector<uint8_t> probe;
    if (!render_test_frame(0, pattern_, probe, err)) {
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

      publish_one(seq++);

      next += std::chrono::milliseconds(1000 / std::max(1, target_fps()));
      const auto now = std::chrono::steady_clock::now();
      if (next < now) next = now;
      std::this_thread::sleep_until(next);
    }
  }

  /// Renders one frame and publishes it through the shared encode path. The
  /// tile payload and the stream encoder read the same BGRA picture, so a
  /// viewer on either path sees the same content.
  void publish_one(uint32_t seq, bool force_keyframe = false) {
    const uint16_t tile = static_cast<uint16_t>(
        std::max<int>(64, options_.tile_size == 0 ? 128 : options_.tile_size));
    pattern_.tile = tile;

    const uint64_t capture_start_us = epoch_us();
    std::string err;
    if (!render_test_frame(seq, pattern_, pixels_, err)) return;

    const uint16_t width = pattern_.width;
    const uint16_t height = pattern_.height;
    const std::size_t stride = static_cast<std::size_t>(width) * 4u;
    if (previous_.size() != pixels_.size()) {
      previous_.assign(pixels_.size(), 0);
      have_previous_ = false;
    }
    // The pattern advances every frame, so a keyframe every 60 frames keeps
    // the delta and keyframe paths both exercised; a monitor switch forces
    // one because the canvas size changed underneath the decoder.
    const bool keyframe = force_keyframe || !have_previous_ ||
                          (seq % 60u == 0u);

    protocol::frame_header header;
    header.frame_seq = seq;
    header.codec = static_cast<uint8_t>(protocol::codec::bgra);
    header.flags = keyframe ? protocol::kFrameFlagKeyframe
                            : protocol::kFrameFlagPartial;
    header.screen_w = width;
    header.screen_h = height;
    header.tile_w = tile;
    header.tile_h = tile;

    std::vector<protocol::tile_blob> tiles;
    build_changed_tiles(pixels_.data(), stride, width, height, tile,
                        previous_.data(), keyframe, /*dirty=*/nullptr,
                        /*force_opaque=*/false,
                        quality_change_threshold(options_.change_threshold),
                        tiles);

    encode_options encoding;
    encoding.compress = options_.compress && quality_compress();
    encoding.format = quality_format();
    encoding.effort = quality_effort();
    encoding.av1_qp = quality_av1_qp();
    encoding.av1_grayscale = quality_av1_grayscale();
    encoding.tile_downscale = quality_tile_downscale();
    bool stream_keyframe = false;
    encoding.av1_stream =
        stream_for_frame(tiles, width, height, stream_keyframe);
    encoding.av1_stream_keyframe = stream_keyframe;
    encoding.av1_stream_qp = quality_av1_qp_stream();

    std::vector<uint8_t> payload;
    std::vector<uint8_t> av1_payload;
    bool av1_only = false;
    const uint64_t encode_start_us = epoch_us();
    if (!encode_capture_frame(header, tiles, encoding, pixels_.data(), stride,
                              payload, &av1_payload, err, &av1_only)) {
      return;
    }
    const uint64_t encode_end_us = epoch_us();

    auto frame = std::make_shared<captured_frame>();
    frame->seq = seq;
    frame->ts_us = encode_end_us;
    frame->capture_start_us = capture_start_us;
    frame->capture_done_us = encode_start_us;
    // Encoding is real work now (tiles, deflate, the stream encoder), so the
    // latency line reports the actual encode time instead of the render time.
    frame->encode_start_us = encode_start_us;
    frame->encode_end_us = encode_end_us;
    frame->trigger =
        have_previous_ ? capture_trigger::timer : capture_trigger::initial;
    frame->trigger_us = capture_start_us;
    frame->keyframe = keyframe;
    frame->width = width;
    frame->height = height;
    frame->tile_w = tile;
    frame->tile_h = tile;
    frame->codec = header.codec;
    frame->payload = std::move(payload);
    frame->av1_payload = std::move(av1_payload);
    frame->av1_only = av1_only;
    publish(std::move(frame));
    have_previous_ = true;
  }

  capture_options options_;
  test_pattern_options pattern_;
  /// Current picture and the last picture the clients saw; the delta between
  /// them is what `build_changed_tiles` turns into tiles.
  std::vector<uint8_t> pixels_;
  std::vector<uint8_t> previous_;
  bool have_previous_ = false;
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
