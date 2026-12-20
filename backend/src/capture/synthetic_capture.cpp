#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <mutex>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "capture/capture.h"
#include "capture/frame_encode.h"
#include "platform/display_layout.h"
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
    if (const char* path = std::getenv("MOLINK_SYNTHETIC_HOTPLUG_FILE")) {
      if (*path) hotplug_file_ = path;
    }
    monitors_ = make_monitors(options_.synthetic_displays,
                              options_.synthetic_width,
                              options_.synthetic_height, rotation_);
    int initial = options_.display_index;
    if (initial < 0 || initial >= static_cast<int>(monitors_.size())) initial = 0;
    current_.store(initial);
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

  std::vector<display_info> displays() const override {
    std::lock_guard<std::mutex> lock(monitors_mutex_);
    return monitors_;
  }
  int current_display() const override { return current_.load(); }
  display_info current_display_info() const override {
    std::lock_guard<std::mutex> lock(monitors_mutex_);
    return monitors_[static_cast<std::size_t>(current_.load())];
  }
  bool select_display(int index) override {
    std::lock_guard<std::mutex> lock(monitors_mutex_);
    if (index < 0 || index >= static_cast<int>(monitors_.size())) return false;
    requested_display_.store(index);
    return true;
  }

 private:
  /// Lay out the monitors this source publishes. Every extra monitor is
  /// narrower and shorter than the one before it, which keeps a switch visible
  /// in the frame size and in the welcome list without a display server.
  /// A quarter-turn rotation swaps width and height, the same way a rotated
  /// panel reports its rotated mode.
  static std::vector<display_info> make_monitors(int count, int base_width,
                                                 int base_height,
                                                 int rotation) {
    if (count < 1) count = 1;
    if (count > 8) count = 8;
    const bool quarter_turn = rotation == 90 || rotation == 270;
    std::vector<display_info> monitors;
    int x = 0;
    for (int i = 0; i < count; ++i) {
      display_info info;
      info.index = i;
      info.name = "Synthetic " + std::to_string(i + 1);
      int width = std::max<int>(160, base_width - i * 80);
      int height = std::max<int>(120, base_height - i * 40);
      if (quarter_turn) std::swap(width, height);
      info.width = static_cast<uint16_t>(width);
      info.height = static_cast<uint16_t>(height);
      info.x = x;
      info.y = 0;
      info.input_width = info.width;
      info.input_height = info.height;
      info.primary = (i == 0);
      x += info.width;
      monitors.push_back(info);
    }
    return monitors;
  }

  /// Rotation comes from the hotplug file as `rot=<degrees>` or a bare
  /// degree value; an absent token means the panels are upright.
  static int parse_rotation(const std::string& token, int fallback) {
    if (token.empty()) return 0;
    std::string text = token;
    if (text.rfind("rot=", 0) == 0) text = text.substr(4);
    int degrees = 0;
    if (std::sscanf(text.c_str(), "%d", &degrees) != 1) return fallback;
    if (degrees == 0 || degrees == 90 || degrees == 180 || degrees == 270) {
      return degrees;
    }
    return fallback;
  }

  bool valid_monitor(int index) const {
    std::lock_guard<std::mutex> lock(monitors_mutex_);
    return index >= 0 && index < static_cast<int>(monitors_.size());
  }

  /// Point the pattern at one of the published monitors.
  void apply_monitor(int index) {
    display_info info;
    {
      std::lock_guard<std::mutex> lock(monitors_mutex_);
      info = monitors_[static_cast<std::size_t>(index)];
    }
    pattern_.width = info.width;
    pattern_.height = info.height;
  }

  /// Re-read the hotplug control file, when one was configured, and apply a
  /// new monitor list. Only the synthetic source uses this: it lets the
  /// end-to-end probe unplug the captured monitor without a display server,
  /// through the same display_change_notice path the real backends use.
  ///
  /// The file holds `<count>` or `<count> <width>x<height>` with an optional
  /// trailing `rot=<degrees>` (0/90/180/270). The optional geometry sets the
  /// size of the first monitor (the others keep their per-index shrink), and
  /// the rotation applies to every synthetic panel: a quarter turn swaps its
  /// width and height. That lets the same file drive a resize (notice carries
  /// `resize`) or a rotation (notice carries `rotate`, the more specific
  /// reason even when the dimensions change too).
  bool poll_hotplug() {
    if (hotplug_file_.empty()) return false;
    std::ifstream input(hotplug_file_);
    int count = 0;
    if (!(input >> count)) return false;
    std::string geometry;
    input >> geometry;
    std::string rotation_token;
    input >> rotation_token;
    int base_width = static_cast<int>(options_.synthetic_width);
    int base_height = static_cast<int>(options_.synthetic_height);
    if (!geometry.empty()) {
      int width = 0;
      int height = 0;
      if (std::sscanf(geometry.c_str(), "%dx%d", &width, &height) == 2 &&
          width > 0 && height > 0) {
        base_width = width;
        base_height = height;
      }
    }
    if (count < 1) count = 1;
    if (count > 8) count = 8;
    const int next_rotation = parse_rotation(rotation_token, rotation_);

    std::vector<display_info> monitor_list =
        make_monitors(count, base_width, base_height, next_rotation);
    std::vector<display_layout_entry> next_layout;
    next_layout.reserve(monitor_list.size());
    for (const display_info& item : monitor_list) {
      display_layout_entry entry;
      entry.name = item.name;
      entry.x = item.x;
      entry.y = item.y;
      entry.width = item.width;
      entry.height = item.height;
      entry.rotation = next_rotation;
      entry.primary = item.primary;
      next_layout.push_back(entry);
    }

    display_change_notice notice;
    int next_index = 0;
    {
      std::lock_guard<std::mutex> lock(monitors_mutex_);
      std::vector<display_layout_entry> layout;
      layout.reserve(monitors_.size());
      for (const display_info& item : monitors_) {
        display_layout_entry entry;
        entry.name = item.name;
        entry.x = item.x;
        entry.y = item.y;
        entry.width = item.width;
        entry.height = item.height;
        entry.rotation = rotation_;
        entry.primary = item.primary;
        layout.push_back(entry);
      }
      const display_change_reason reason =
          compare_display_layouts(layout, next_layout);
      if (reason == display_change_reason::none) return false;
      const std::string current_name =
          monitors_[static_cast<std::size_t>(current_.load())].name;
      next_index = next_display_index(next_layout, current_name);
      monitors_ = std::move(monitor_list);
      rotation_ = next_rotation;
      current_.store(next_index);
      notice.displays = monitors_;
      const display_info& shown =
          monitors_[static_cast<std::size_t>(next_index)];
      notice.index = next_index;
      notice.width = shown.width;
      notice.height = shown.height;
      notice.primary = shown.primary;
      notice.scale = shown.scale;
      notice.reason = reason;
    }
    note_display_change(std::move(notice));
    return true;
  }

  void run() {
    auto next = std::chrono::steady_clock::now();
    uint32_t seq = 0;

    // One frame up front so the welcome message and /api/info can report the
    // screen size before any client asks for pixels.
    if (publish_one(seq)) ++seq;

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
      if (requested >= 0 && requested != current_.load() &&
          valid_monitor(requested)) {
        current_.store(requested);
        apply_monitor(requested);
        if (publish_one(seq, /*force_keyframe=*/true)) ++seq;
        next = std::chrono::steady_clock::now();
      }

      if (!hotplug_file_.empty() &&
          std::chrono::steady_clock::now() >= next_hotplug_poll_) {
        next_hotplug_poll_ =
            std::chrono::steady_clock::now() + std::chrono::milliseconds(200);
        if (poll_hotplug()) {
          apply_monitor(current_.load());
          if (publish_one(seq, /*force_keyframe=*/true)) ++seq;
          next = std::chrono::steady_clock::now();
        }
      }

      if (publish_one(seq)) ++seq;

      next += std::chrono::milliseconds(1000 / std::max(1, target_fps()));
      const auto now = std::chrono::steady_clock::now();
      if (next < now) next = now;
      std::this_thread::sleep_until(next);
    }
  }

  /// Renders one frame and publishes it through the shared encode path. The
  /// tile payload and the stream encoder read the same BGRA picture, so a
  /// viewer on either path sees the same content. Returns true when a frame
  /// was published; a held stream picture returns false without consuming the
  /// sequence number.
  bool publish_one(uint32_t seq, bool force_keyframe = false) {
    const uint16_t tile = static_cast<uint16_t>(
        std::max<int>(64, options_.tile_size == 0 ? 128 : options_.tile_size));
    pattern_.tile = tile;

    const uint64_t capture_start_us = epoch_us();
    std::string err;
    if (!render_test_frame(seq, pattern_, pixels_, err)) return false;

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
    encoding.stream_only = stream_only_mode();

    std::vector<uint8_t> payload;
    std::vector<uint8_t> av1_payload;
    bool av1_only = false;
    bool held = false;
    const uint64_t encode_start_us = epoch_us();
    if (!encode_capture_frame(header, tiles, encoding, pixels_.data(), stride,
                              payload, &av1_payload, err, &av1_only, &held)) {
      return false;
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
    return true;
  }

  capture_options options_;
  test_pattern_options pattern_;
  /// Current picture and the last picture the clients saw; the delta between
  /// them is what `build_changed_tiles` turns into tiles.
  std::vector<uint8_t> pixels_;
  std::vector<uint8_t> previous_;
  bool have_previous_ = false;
  /// Published monitors. The synthetic hotplug path can re-enumerate them at
  /// runtime, so readers take monitors_mutex_ (only current_ is atomic).
  mutable std::mutex monitors_mutex_;
  std::vector<display_info> monitors_;
  /// Rotation the current monitors were published with; only the layout
  /// comparison and the hotplug file see it.
  int rotation_ = 0;
  std::atomic<int> current_{0};
  std::atomic<int> requested_display_{-1};
  /// Control file for the simulated hotplug (empty when not configured).
  std::string hotplug_file_;
  std::chrono::steady_clock::time_point next_hotplug_poll_{};
  std::thread thread_;
};

}  // namespace

std::unique_ptr<capture_source> make_synthetic_capture(
    const capture_options& options) {
  return std::unique_ptr<capture_source>(new synthetic_capture(options));
}

}  // namespace molink
