#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <fstream>
#include <mutex>
#include <string>
#include <thread>
#include <set>
#include <sstream>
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

int env_int(const char* name, int fallback) {
  const char* value = std::getenv(name);
  if (value == nullptr || *value == '\0') return fallback;
  char* end = nullptr;
  const long parsed = std::strtol(value, &end, 10);
  if (end == value || parsed < 0) return fallback;
  return static_cast<int>(parsed);
}

/// Reads the probe's drop/slow control files. The probe writes a line with
/// `col,row` cells (or `all`) while it wants them withheld from the wire; an
/// empty or missing file means no cells are withheld.
std::vector<std::pair<int, int>> read_drop_cells(const std::string& path) {
  std::vector<std::pair<int, int>> cells;
  if (path.empty()) return cells;
  std::ifstream input(path);
  if (!input) return cells;
  std::string token;
  while (input >> token) {
    if (token == "all" || token == "*") {
      cells.clear();
      cells.emplace_back(-1, -1);
      return cells;
    }
    int col = 0;
    int row = 0;
    if (std::sscanf(token.c_str(), "%d,%d", &col, &row) == 2 &&
        col >= 0 && row >= 0) {
      cells.emplace_back(col, row);
    }
  }
  return cells;
}

int read_slow_ms(const std::string& path) {
  if (path.empty()) return 0;
  std::ifstream input(path);
  if (!input) return 0;
  int ms = 0;
  if (!(input >> ms)) return 0;
  return ms < 0 ? 0 : ms;
}

/// Removes one screen rectangle from a tile blob, copying the remaining
/// pieces into @p out. Used by the probe hook that withholds a cell from the
/// wire while keeping its host-side clock fresh.
void subtract_rect_from_tile(const protocol::tile_blob& tile, int drop_x,
                             int drop_y, int drop_w, int drop_h,
                             std::vector<protocol::tile_blob>& out) {
  const int tx = tile.x;
  const int ty = tile.y;
  const int tw = tile.w;
  const int th = tile.h;
  const int ix0 = std::max(tx, drop_x);
  const int iy0 = std::max(ty, drop_y);
  const int ix1 = std::min(tx + tw, drop_x + drop_w);
  const int iy1 = std::min(ty + th, drop_y + drop_h);
  if (ix0 >= ix1 || iy0 >= iy1) {
    out.push_back(tile);
    return;
  }
  auto emit = [&](int x, int y, int w, int h) {
    if (w <= 0 || h <= 0) return;
    protocol::tile_blob piece;
    piece.x = static_cast<uint16_t>(x);
    piece.y = static_cast<uint16_t>(y);
    piece.w = static_cast<uint16_t>(w);
    piece.h = static_cast<uint16_t>(h);
    piece.flags = tile.flags;
    piece.data.resize(static_cast<std::size_t>(w) * h * 4);
    const int sx = x - tx;
    const int sy = y - ty;
    for (int row = 0; row < h; ++row) {
      const std::size_t src =
          (static_cast<std::size_t>(sy + row) * tw + sx) * 4;
      std::memcpy(piece.data.data() + static_cast<std::size_t>(row) * w * 4,
                  tile.data.data() + src, static_cast<std::size_t>(w) * 4);
    }
    out.push_back(std::move(piece));
  };
  // Top and bottom full-width bands, then left/right of the middle band.
  emit(tx, ty, tw, iy0 - ty);
  emit(tx, iy1, tw, ty + th - iy1);
  const int mid_h = iy1 - iy0;
  if (mid_h > 0) {
    emit(tx, iy0, ix0 - tx, mid_h);
    emit(ix1, iy0, tx + tw - ix1, mid_h);
  }
}

/// Fallback source: the animated test pattern, exposed through the same
/// interface as a real display so the rest of the pipeline never branches on
/// where frames came from.
///
/// Rendering (sampling) and encoding run on separate threads with a bounded
/// sample queue between them. The sampler renders at the capture target rate
/// and pushes timestamped pixels; the encoder picks frames at the adaptive
/// waterline depth (see capture_pacing_policy), so a slow encoder drops old
/// samples instead of stalling the sampler or leaving the queue empty.
class synthetic_capture : public capture_base {
 public:
  explicit synthetic_capture(const capture_options& options)
      : capture_base(options.fps), options_(options) {
    if (const char* path = std::getenv("MOLINK_SYNTHETIC_HOTPLUG_FILE")) {
      if (*path) hotplug_file_ = path;
    }
    encode_delay_ms_ = env_int("MOLINK_SYNTHETIC_ENCODE_MS", 0);
    stall_ms_ = env_int("MOLINK_SYNTHETIC_STALL_MS", 0);
    stall_after_ms_ = env_int("MOLINK_SYNTHETIC_STALL_AFTER_MS", 0);
    static_pattern_ = env_int("MOLINK_SYNTHETIC_STATIC", 0) != 0;
    const int width_override = env_int("MOLINK_SYNTHETIC_WIDTH", 0);
    const int height_override = env_int("MOLINK_SYNTHETIC_HEIGHT", 0);
    if (width_override > 0 && height_override > 0) {
      options_.synthetic_width = static_cast<uint16_t>(width_override);
      options_.synthetic_height = static_cast<uint16_t>(height_override);
    }
    if (const char* path = std::getenv("MOLINK_SYNTHETIC_DROP_FILE")) {
      if (*path) drop_file_ = path;
    }
    if (const char* path = std::getenv("MOLINK_SYNTHETIC_SLOW_FILE")) {
      if (*path) slow_file_ = path;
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

    pacing_.reset(target_fps());
    running_.store(true);
    encode_thread_ = std::thread([this] { encode_run(); });
    thread_ = std::thread([this] { sample_run(); });
    return true;
  }

  void stop() override {
    running_.store(false);
    queue_cv_.notify_all();
    notify_wake();
    if (thread_.joinable()) thread_.join();
    if (encode_thread_.joinable()) encode_thread_.join();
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
  bool copy_pixels(std::vector<uint8_t>& out, int& width,
                   int& height) override {
    std::lock_guard<std::mutex> lock(pixels_mutex_);
    if (pixels_.empty() || last_width_ == 0 || last_height_ == 0) return false;
    out = pixels_;
    width = last_width_;
    height = last_height_;
    return true;
  }

 private:
  /// One sampled picture waiting for the encoder. `seq` is the sampler's
  /// monotonic sequence used by the waterline policy; `render_seq` feeds the
  /// animated pattern.
  struct sample {
    uint64_t seq = 0;
    uint32_t render_seq = 0;
    uint64_t ts_us = 0;
    uint64_t capture_start_us = 0;
    uint64_t capture_done_us = 0;
    uint64_t trigger_us = 0;
    capture_trigger trigger = capture_trigger::timer;
    uint16_t width = 0;
    uint16_t height = 0;
    uint16_t tile = 0;
    bool force_keyframe = false;
    std::vector<uint8_t> pixels;
  };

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
  /// new monitor list.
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

  void push_sample(sample item) {
    const uint64_t now_us = item.ts_us != 0 ? item.ts_us : epoch_us();
    const std::size_t max_frames = static_cast<std::size_t>(
        std::clamp(pacing_target_fps() * 3, 8, 180));
    {
      std::lock_guard<std::mutex> lock(queue_mutex_);
      queue_bytes_ += item.pixels.size();
      queue_.push_back(std::move(item));
      // Keep the newest frame even when everything else is over the limits.
      while (queue_.size() > 1) {
        const sample& front = queue_.front();
        const bool too_old =
            front.ts_us < now_us && now_us - front.ts_us > kPacingMaxAgeUs;
        const bool too_many = queue_.size() > max_frames;
        const bool too_big = queue_bytes_ > kMaxQueueBytes;
        if (!too_old && !too_many && !too_big) break;
        queue_bytes_ -= front.pixels.size();
        queue_.pop_front();
      }
    }
    pacing_.note_sample(now_us);
    queue_cv_.notify_one();
  }

  /// Sampling thread: render at the capture cadence and push raw pixels. It
  /// never encodes, so a slow encoder cannot slow the sampler down.
  void sample_run() {
    const uint16_t tile = static_cast<uint16_t>(
        std::max<int>(64, options_.tile_size == 0 ? 128 : options_.tile_size));
    pattern_.tile = tile;
    auto next = std::chrono::steady_clock::now();
    uint64_t sample_seq = 0;
    uint32_t render_seq = 0;
    bool pending_force_keyframe = true;

    // One frame up front so the welcome message and /api/info can report the
    // screen size before any client asks for pixels.
    while (running_.load()) {
      if (!active_.load()) {
        std::this_thread::sleep_for(std::chrono::milliseconds(200));
        next = std::chrono::steady_clock::now();
        continue;
      }

      // A viewer asked for another monitor. The size of the picture changes,
      // so the next frame has to be a keyframe.
      const int requested = requested_display_.exchange(-1);
      if (requested >= 0 && requested != current_.load() &&
          valid_monitor(requested)) {
        current_.store(requested);
        apply_monitor(requested);
        pending_force_keyframe = true;
      }

      if (!hotplug_file_.empty() &&
          std::chrono::steady_clock::now() >= next_hotplug_poll_) {
        next_hotplug_poll_ =
            std::chrono::steady_clock::now() + std::chrono::milliseconds(200);
        if (poll_hotplug()) {
          apply_monitor(current_.load());
          pending_force_keyframe = true;
        }
      }

      sample item;
      item.seq = ++sample_seq;
      item.render_seq = render_seq;
      item.tile = tile;
      item.capture_start_us = epoch_us();
      item.trigger_us = item.capture_start_us;
      item.trigger = sample_seq == 1 ? capture_trigger::initial
                                     : capture_trigger::timer;
      if (keyframe_requested_.exchange(false)) pending_force_keyframe = true;
      item.force_keyframe = pending_force_keyframe;
      pending_force_keyframe = false;
      std::string err;
      const uint32_t pattern_seq = static_pattern_ ? 0u : render_seq;
      if (render_test_frame(pattern_seq, pattern_, item.pixels, err)) {
        item.capture_done_us = epoch_us();
        item.ts_us = item.capture_done_us;
        item.width = pattern_.width;
        item.height = pattern_.height;
        push_sample(std::move(item));
      }
      ++render_seq;

      const int fps = std::max(1, pacing_target_fps());
      next += std::chrono::milliseconds(1000 / fps);
      const auto now = std::chrono::steady_clock::now();
      if (next < now) next = now;
      wait_until(next);
    }
  }

  /// Encoding thread: pick samples at the adaptive waterline and encode them.
  void encode_run() {
    const auto start = std::chrono::steady_clock::now();
    bool stalled_once = false;
    while (running_.load()) {
      // Test hook: simulate a long encoder stall between frames. The sampler
      // keeps running, so when the encoder resumes the waterline sees an
      // expired backlog and takes the newest sample immediately.
      if (stall_ms_ > 0 && !stalled_once) {
        const auto elapsed_ms =
            std::chrono::duration_cast<std::chrono::milliseconds>(
                std::chrono::steady_clock::now() - start)
                .count();
        if (elapsed_ms >= stall_after_ms_) {
          stalled_once = true;
          std::this_thread::sleep_for(std::chrono::milliseconds(stall_ms_));
        }
      }
      sample chosen;
      bool have_chosen = false;
      bool pick_forced = false;
      uint64_t pick_age_us = 0;
      int pick_queue = 0;
      {
        std::unique_lock<std::mutex> lock(queue_mutex_);
        while (running_.load() && queue_.empty()) {
          queue_cv_.wait_for(lock, std::chrono::milliseconds(20));
        }
        if (queue_.empty()) continue;
        std::vector<uint64_t> seqs;
        std::vector<uint64_t> timestamps;
        seqs.reserve(queue_.size());
        timestamps.reserve(queue_.size());
        for (const sample& queued : queue_) {
          seqs.push_back(queued.seq);
          timestamps.push_back(queued.ts_us);
        }
        const pacing_pick pick = pacing_.pick(seqs, timestamps, last_picked_seq_,
                                             epoch_us());
        if (pick.status == pacing_pick_status::wait) {
          queue_cv_.wait_for(lock, std::chrono::milliseconds(2));
          continue;
        }
        if (pick.status != pacing_pick_status::ready) {
          queue_cv_.wait_for(lock, std::chrono::milliseconds(5));
          continue;
        }
        const int end = std::min<int>(pick.index,
                                      static_cast<int>(queue_.size()) - 1);
        for (int i = 0; i <= end; ++i) {
          const std::size_t bytes = queue_.front().pixels.size();
          if (i == end) chosen = std::move(queue_.front());
          queue_bytes_ -= bytes;
          queue_.pop_front();
        }
        last_picked_seq_ = static_cast<int64_t>(chosen.seq);
        pick_forced = pick.forced_latest;
        pick_age_us = pick.age_us;
        pick_queue = pick.queue_size;
        have_chosen = true;
      }
      if (!have_chosen) continue;
      if (pick_forced && std::getenv("MOLINK_STREAM_LOG") != nullptr) {
        std::fprintf(stderr,
                     "host: capture pacing forced_latest picked_age_ms=%llu "
                     "queue=%d\n",
                     static_cast<unsigned long long>(pick_age_us / 1000),
                     pick_queue);
      }
      const uint64_t encode_start = epoch_us();
      if (encode_delay_ms_ > 0) {
        std::this_thread::sleep_for(
            std::chrono::milliseconds(encode_delay_ms_));
      }
      const bool force_keyframe = chosen.force_keyframe || !have_previous_;
      publish_sample(chosen, force_keyframe);
      const uint64_t encode_us =
          epoch_us() > encode_start ? epoch_us() - encode_start : 0;
      note_build_time(encode_us);
      pacing_.note_encode_done(encode_us, epoch_us());
    }
  }

  /// Encodes one sampled picture through the shared encode path.
  bool publish_sample(const sample& item, bool force_keyframe) {
    const uint16_t tile = item.tile;
    const uint16_t width = item.width;
    const uint16_t height = item.height;
    {
      // Latest sampled pixels for tile refresh (copy_pixels): the host packs
      // requested cells straight from the newest sample, never from history.
      std::lock_guard<std::mutex> lock(pixels_mutex_);
      pixels_ = item.pixels;
      last_width_ = width;
      last_height_ = height;
    }
    const std::size_t stride = static_cast<std::size_t>(width) * 4u;
    if (item.pixels.size() != stride * height) return false;
    if (previous_.size() != item.pixels.size()) {
      previous_.assign(item.pixels.size(), 0);
      have_previous_ = false;
    }
    const tile_pack_strategy strategy = tile_pack_mode();
    const int slow_ms = read_slow_ms(slow_file_);
    if (slow_ms > 0) note_tile_pack_build_us(static_cast<uint64_t>(slow_ms) * 1000);
    std::size_t served_cells = 0;
    std::vector<tile_dirty_rect> forced = take_tile_refresh(&served_cells);
    const bool had_refresh = !forced.empty();
    // The pattern advances every frame, so a keyframe every 60 frames keeps
    // the delta and keyframe paths both exercised; a monitor switch forces
    // one because the canvas size changed underneath the decoder.
    bool keyframe = force_keyframe || !have_previous_ ||
                    (!static_pattern_ && item.render_seq % 60u == 0u) ||
                    strategy == tile_pack_strategy::full;

    protocol::frame_header header;
    const uint32_t frame_seq = peek_capture_seq();
    header.frame_seq = frame_seq;
    header.codec = static_cast<uint8_t>(protocol::codec::bgra);
    header.flags = keyframe ? protocol::kFrameFlagKeyframe
                            : protocol::kFrameFlagPartial;
    header.screen_w = width;
    header.screen_h = height;
    header.tile_w = tile;
    header.tile_h = tile;

    std::vector<protocol::tile_blob> tiles;
    const tile_pack_layout pack_mode =
        strategy == tile_pack_strategy::cells ? tile_pack_layout::cells
                                              : tile_pack_layout::rects;
    build_changed_tiles(item.pixels.data(), stride, width, height, tile,
                        previous_.data(), keyframe, /*dirty=*/nullptr,
                        /*force_opaque=*/false,
                        quality_change_threshold(options_.change_threshold),
                        tiles, had_refresh ? &forced : nullptr, pack_mode);
    const auto cell_rect = [width, height](int col, int row) {
      tile_dirty_rect rect;
      rect.x = col * 128;
      rect.y = row * 128;
      rect.width = std::min(128, static_cast<int>(width) - rect.x);
      rect.height = std::min(128, static_cast<int>(height) - rect.y);
      rect.valid = rect.width > 0 && rect.height > 0;
      return rect;
    };
    const auto overlaps_forced = [&forced](const tile_dirty_rect& rect) {
      for (const tile_dirty_rect& request : forced) {
        if (static_cast<int>(rect.x) < request.x + request.width &&
            request.x < static_cast<int>(rect.x + rect.width) &&
            static_cast<int>(rect.y) < request.y + request.height &&
            request.y < static_cast<int>(rect.y + rect.height)) {
          return true;
        }
      }
      return false;
    };
    const std::vector<std::pair<int, int>> drop_cells =
        read_drop_cells(drop_file_);
    const bool drop_all = !drop_cells.empty() && drop_cells.front().first < 0;
    if (!drop_cells.empty()) {
      std::vector<protocol::tile_blob> kept;
      for (const protocol::tile_blob& blob : tiles) {
        std::vector<protocol::tile_blob> current{blob};
        const int cols = static_cast<int>(
            (width + 127) / 128);
        const int rows = static_cast<int>(
            (height + 127) / 128);
        for (int row = 0; row < rows; ++row) {
          for (int col = 0; col < cols; ++col) {
            bool drop = drop_all;
            if (!drop) {
              for (const auto& cell : drop_cells) {
                if (cell.first == col && cell.second == row) drop = true;
              }
            }
            if (!drop) continue;
            const tile_dirty_rect cell = cell_rect(col, row);
            if (!cell.valid || overlaps_forced(cell)) continue;
            std::vector<protocol::tile_blob> next;
            for (const protocol::tile_blob& piece : current) {
              subtract_rect_from_tile(piece, cell.x, cell.y, cell.width,
                                      cell.height, next);
            }
            current = std::move(next);
          }
        }
        for (protocol::tile_blob& piece : current) kept.push_back(std::move(piece));
      }
      tiles = std::move(kept);
    }
    // A refresh that covers most of the screen is cheaper as one complete
    // picture (the same rule the request path uses): mark it a keyframe and
    // rebuild every cell as one blob.
    if (had_refresh && !keyframe &&
        tiles_coverage(tiles, width, height) >= 0.65) {
      keyframe = true;
      header.flags = protocol::kFrameFlagKeyframe;
      tiles.clear();
      build_changed_tiles(item.pixels.data(), stride, width, height, tile,
                          previous_.data(), /*keyframe=*/true,
                          /*dirty=*/nullptr, /*force_opaque=*/false,
                          quality_change_threshold(options_.change_threshold),
                          tiles, nullptr, tile_pack_layout::rects);
    }
    if (keyframe) {
      // A keyframe carries the whole picture; a withheld cell must not linger
      // in the dropped set forever.
      const std::vector<protocol::tile_blob> before_drop = tiles;
      (void)before_drop;
    }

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
    std::string err;
    const uint64_t encode_start_us = epoch_us();
    if (!encode_capture_frame(header, tiles, encoding, item.pixels.data(),
                              stride, payload, &av1_payload, err, &av1_only,
                              &held)) {
      return false;
    }
    const uint64_t encode_end_us = epoch_us();

    const uint32_t published_seq =
        publish_capture_seq(frame_seq, payload, av1_payload);
    auto frame = std::make_shared<captured_frame>();
    frame->seq = published_seq;
    frame->ts_us = encode_end_us;
    frame->capture_start_us = item.capture_start_us;
    frame->capture_done_us = item.capture_done_us;
    frame->encode_start_us = encode_start_us;
    frame->encode_end_us = encode_end_us;
    frame->trigger = item.trigger;
    frame->trigger_us = item.trigger_us;
    frame->keyframe = keyframe;
    frame->width = width;
    frame->height = height;
    frame->tile_w = tile;
    frame->tile_h = tile;
    frame->codec = header.codec;
    frame->payload = std::move(payload);
    frame->av1_payload = std::move(av1_payload);
    frame->av1_only = av1_only;
    const uint64_t frame_ts = frame->ts_us;
    const uint32_t frame_seq_for_clock = frame->seq;
    publish(std::move(frame));
    if (!drop_cells.empty() && !av1_only) {
      const int cols = static_cast<int>((width + 127) / 128);
      const int rows = static_cast<int>((height + 127) / 128);
      std::vector<std::pair<int, int>> touched;
      for (int row = 0; row < rows; ++row) {
        for (int col = 0; col < cols; ++col) {
          bool drop = drop_all;
          if (!drop) {
            for (const auto& cell : drop_cells) {
              if (cell.first == col && cell.second == row) drop = true;
            }
          }
          if (!drop) continue;
          const tile_dirty_rect cell = cell_rect(col, row);
          if (!cell.valid || overlaps_forced(cell)) continue;
          touched.emplace_back(col, row);
        }
      }
      touch_cell_clock(touched, frame_ts, frame_seq_for_clock);
    }
    have_previous_ = true;
    return true;
  }

  capture_options options_;
  test_pattern_options pattern_;
  /// Previous encoded picture; only the encoding thread touches it.
  std::vector<uint8_t> previous_;
  bool have_previous_ = false;
  /// Simulated encoder cost / stall for the pacing probe.
  int encode_delay_ms_ = 0;
  int stall_ms_ = 0;
  int stall_after_ms_ = 0;
  /// Latest sampled picture kept for copy_pixels (tile refresh).
  mutable std::mutex pixels_mutex_;
  std::vector<uint8_t> pixels_;
  int last_width_ = 0;
  int last_height_ = 0;
  /// Probe controls: a static pattern, cells withheld from the wire, and an
  /// injected build cost that drives the adaptive pack strategy.
  bool static_pattern_ = false;
  std::string drop_file_;
  std::string slow_file_;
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
  /// Sample queue between the sampler and the encoder. Raw pixels are bounded
  /// by both a frame count (about 3 s at the target rate) and a byte cap; the
  /// newest frame always stays.
  static constexpr std::size_t kMaxQueueBytes = 128u * 1024u * 1024u;
  std::mutex queue_mutex_;
  std::condition_variable queue_cv_;
  std::deque<sample> queue_;
  std::size_t queue_bytes_ = 0;
  int64_t last_picked_seq_ = -1;
  std::thread thread_;
  std::thread encode_thread_;
};

}  // namespace

std::unique_ptr<capture_source> make_synthetic_capture(
    const capture_options& options) {
  return std::unique_ptr<capture_source>(new synthetic_capture(options));
}

}  // namespace molink
