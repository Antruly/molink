#include "capture/capture.h"

#if defined(_WIN32)

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "capture/cursor_pixels.h"
#include "capture/frame_encode.h"
#include "capture/remote_cursor_gate.h"
#include "platform/damage_region.h"
#include "protocol/frame_packet.h"

namespace molink {
namespace {

uint64_t epoch_us() {
  using namespace std::chrono;
  return static_cast<uint64_t>(
      duration_cast<microseconds>(system_clock::now().time_since_epoch())
          .count());
}

/// Win7 has no DXGI Desktop Duplication (it arrived with Windows 8), so this
/// backend grabs the composited desktop with BitBlt. It shares the tiling,
/// diffing and encoding path with the DXGI source; only the pixel acquisition
/// differs. Multi-monitor layouts are captured as one virtual screen.
class gdi_capture final : public capture_base {
 public:
  explicit gdi_capture(const capture_options& options)
      : capture_base(options.fps),
        options_(options),
        cursor_gate_(options.show_remote_cursor) {}
  ~gdi_capture() override { stop(); }

  bool start(std::string& err) override {
    if (running_.load()) return true;
    screen_dc_ = GetDC(nullptr);
    if (screen_dc_ == nullptr) {
      err = "GetDC(NULL) failed";
      return false;
    }
    x_ = GetSystemMetrics(SM_XVIRTUALSCREEN);
    y_ = GetSystemMetrics(SM_YVIRTUALSCREEN);
    width_ = static_cast<uint16_t>(GetSystemMetrics(SM_CXVIRTUALSCREEN));
    height_ = static_cast<uint16_t>(GetSystemMetrics(SM_CYVIRTUALSCREEN));
    if (width_ == 0 || height_ == 0) {
      err = "the desktop has no capture area";
      release();
      return false;
    }
    mem_dc_ = CreateCompatibleDC(screen_dc_);
    if (mem_dc_ == nullptr) {
      err = "CreateCompatibleDC failed";
      release();
      return false;
    }
    BITMAPINFO info{};
    info.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    info.bmiHeader.biWidth = width_;
    info.bmiHeader.biHeight = -static_cast<LONG>(height_);
    info.bmiHeader.biPlanes = 1;
    info.bmiHeader.biBitCount = 32;
    info.bmiHeader.biCompression = BI_RGB;
    bitmap_ = CreateDIBSection(mem_dc_, &info, DIB_RGB_COLORS, &bits_,
                               nullptr, 0);
    if (bitmap_ == nullptr || bits_ == nullptr) {
      err = "CreateDIBSection failed";
      release();
      return false;
    }
    old_bitmap_ = SelectObject(mem_dc_, bitmap_);
    running_.store(true);
    thread_ = std::thread([this] { run(); });
    return true;
  }

  void stop() override {
    running_.store(false);
    if (thread_.joinable()) thread_.join();
    release();
  }

  std::string backend() const override { return "gdi"; }
  /// GDI reads the same bitmap on every frame and rediscovers changes with
  /// the tile diff, so there is no change source to name beyond the timer.
  /// /api/stats still reports it so a panel shows one vocabulary per host.
  std::string damage_mode() const override { return "timer-only"; }
  bool is_real() const override { return true; }
  /// The cursor is reported separately; BitBlt SRCCOPY does not include it.
  bool remote_cursor() const override { return cursor_gate_.enabled(); }
  void set_show_remote_cursor(bool enabled) override {
    cursor_gate_.set_enabled(enabled);
  }

  std::vector<display_info> displays() const override {
    return {current_display_info()};
  }
  int current_display() const override { return 0; }
  display_info current_display_info() const override {
    display_info info;
    info.index = 0;
    info.name = "Desktop";
    info.x = x_;
    info.y = y_;
    info.width = width_;
    info.height = height_;
    info.input_width = width_;
    info.input_height = height_;
    info.primary = true;
    return info;
  }
  bool select_display(int index) override { return index == 0; }

  bool copy_pixels(std::vector<uint8_t>& out, int& width, int& height) override {
    // Serve the last encoded view, not the live DIB: the capture thread may be
    // halfway through the next BitBlt, and clients ask for pixels to refresh
    // the image they already have. `previous_` is exactly that image.
    std::lock_guard<std::mutex> lock(pixels_mutex_);
    if (width_ == 0 || height_ == 0) return false;
    const std::size_t bytes = static_cast<std::size_t>(width_) * height_ * 4;
    if (previous_.size() != bytes) return false;
    out = previous_;
    width = width_;
    height = height_;
    return true;
  }

 private:
  void release() {
    if (mem_dc_ != nullptr && old_bitmap_ != nullptr) {
      SelectObject(mem_dc_, old_bitmap_);
      old_bitmap_ = nullptr;
    }
    if (bitmap_ != nullptr) {
      DeleteObject(bitmap_);
      bitmap_ = nullptr;
    }
    bits_ = nullptr;
    if (mem_dc_ != nullptr) {
      DeleteDC(mem_dc_);
      mem_dc_ = nullptr;
    }
    if (screen_dc_ != nullptr) {
      ReleaseDC(nullptr, screen_dc_);
      screen_dc_ = nullptr;
    }
  }

  void run() {
    auto next = std::chrono::steady_clock::now();
    last_publish_ = next - kInputCaptureGap;
    while (running_.load()) {
      if (!active_.load()) {
        std::this_thread::sleep_for(std::chrono::milliseconds(150));
        next = std::chrono::steady_clock::now();
        continue;
      }
      // Plain SRCCOPY: CAPTUREBLT forces DWM to compose on every grab, which
      // made the host cursor (and layered windows) blink -- the same fix the
      // secure-desktop helper already carries. The composed desktop is in the
      // screen DC on every supported Windows version.
      const uint64_t loop_start_us = epoch_us();
      const bool input_ready = input_capture_ready(last_publish_);
      capture_start_us_ = loop_start_us;
      trigger_us_ = input_ready ? pending_input_us() : loop_start_us;
      trigger_ = input_ready ? capture_trigger::input
                             : capture_trigger::timer;
      const auto grab_start = std::chrono::steady_clock::now();
      if (BitBlt(mem_dc_, 0, 0, width_, height_, screen_dc_, x_, y_,
                 SRCCOPY)) {
        capture_done_us_ = epoch_us();
        const auto grab_end = std::chrono::steady_clock::now();
        note_grab(true, width_, height_);
        publish_frame();
        if (std::getenv("MOLINK_STREAM_LOG") != nullptr) {
          static thread_local uint64_t last_log = 0;
          const auto frame_end = std::chrono::steady_clock::now();
          const uint64_t now = GetTickCount64();
          if (now - last_log >= 1000) {
            last_log = now;
            const double grab_ms =
                std::chrono::duration<double, std::milli>(grab_end - grab_start)
                    .count();
            const double frame_ms =
                std::chrono::duration<double, std::milli>(frame_end - grab_end)
                    .count();
            std::fprintf(stderr, "gdi: grab=%.1fms frame=%.1fms target=%d\n",
                         grab_ms, frame_ms, target_fps());
          }
        }
      }
      // Cursor publishing follows the live setting: off clears the viewer's
      // cursor once and stops sampling; on refreshes it every tick even when
      // BitBlt failed (a hidden cursor must not linger).
      if (cursor_gate_.take_clear_needed()) {
        set_cursor(hidden_cursor_snapshot());
      } else if (cursor_gate_.should_poll()) {
        update_cursor();
      }
      next += std::chrono::milliseconds(1000 / std::max(1, target_fps()));
      auto now = std::chrono::steady_clock::now();
      if (next < now) next = now;
      auto deadline = next;
      if (input_priority_pending()) {
        const auto input_deadline = last_publish_ + kInputCaptureGap;
        if (input_deadline > now && input_deadline < deadline) {
          deadline = input_deadline;
        }
      }
      while (std::chrono::steady_clock::now() < deadline) {
        wait_until(deadline);
        if (input_capture_ready(last_publish_)) break;
      }
    }
  }

  void publish_frame() {
    const uint16_t tile =
        options_.tile_size == 0 ? 256 : options_.tile_size;
    const std::size_t stride = static_cast<std::size_t>(width_) * 4;
    const uint8_t* pixels = static_cast<const uint8_t*>(bits_);
    if (pixels == nullptr) return;

    std::lock_guard<std::mutex> lock(pixels_mutex_);
    const auto now = std::chrono::steady_clock::now();
    const int interval_ms =
        periodic_keyframe_ms() > 0 ? periodic_keyframe_ms() : 120000;
    const bool refresh_due =
        now - last_full_ > std::chrono::milliseconds(interval_ms);
    std::size_t served_cells = 0;
    std::vector<tile_dirty_rect> forced = take_tile_refresh(&served_cells);
    const bool had_refresh = !forced.empty();
    const tile_pack_strategy pack_strategy = tile_pack_mode();
    bool keyframe = keyframe_requested_.exchange(false) ||
                          !have_previous_ ||
                          previous_.size() != stride * height_ || refresh_due ||
                          pack_strategy == tile_pack_strategy::full;
    if (keyframe) last_full_ = now;
    if (previous_.size() != stride * height_) {
      previous_.assign(stride * height_, 0);
    }

    protocol::frame_header header;
    const uint32_t frame_seq = peek_capture_seq();
    header.frame_seq = frame_seq;
    header.flags = keyframe ? protocol::kFrameFlagKeyframe
                            : protocol::kFrameFlagPartial;
    header.screen_w = width_;
    header.screen_h = height_;
    header.tile_w = tile;
    header.tile_h = tile;

    const bool stream_pinned =
        stream_always_.load() || std::getenv("MOLINK_STREAM_FORCE") != nullptr ||
        monotonic_ms() < stream_nudge_until_.load();
    const auto build_start = std::chrono::steady_clock::now();
    std::vector<protocol::tile_blob> tiles;
    double moving = 1.0;
    if (stream_pinned) {
      // The stream encoder takes the full picture; the per-pixel tile diff
      // exists only to decide the tile/stream hand-over. Keep previous_
      // current with one memcpy (cheap) so the next real diff is accurate.
      if (previous_.size() != stride * height_) {
        previous_.assign(stride * height_, 0);
      }
      std::memcpy(previous_.data(), pixels, stride * height_);
    } else {
      build_changed_tiles(pixels, stride, width_, height_, tile,
                          previous_.data(), keyframe, nullptr,
                          /*force_opaque=*/true,
                          quality_change_threshold(options_.change_threshold),
                          tiles, had_refresh ? &forced : nullptr,
                          pack_strategy == tile_pack_strategy::cells
                              ? tile_pack_layout::cells
                              : tile_pack_layout::rects);
      int64_t changed = 0;
      for (const auto& tile_blob : tiles) {
        changed += static_cast<int64_t>(tile_blob.w) * tile_blob.h;
      }
      const double area = static_cast<double>(width_) * height_;
      moving = area > 0 ? static_cast<double>(changed) / area : 0.0;
    }

    encode_options encoding;
    encoding.compress = options_.compress && quality_compress();
    encoding.format = quality_format();
    encoding.effort = quality_effort();
    encoding.av1 = av1_for_frame();
    encoding.av1_qp = quality_av1_qp();
    encoding.av1_grayscale = quality_av1_grayscale();
    encoding.av1_downscale = quality_av1_downscale();
    encoding.tile_downscale = quality_tile_downscale();
    encoding.av1_max_area_percent = quality_av1_max_area_percent();
    encoding.av1_full_frame = quality_av1_full_frame();
    encoding.av1_full_screen_until_us = av1_full_screen_until();
    bool stream_keyframe = false;
    encoding.av1_stream = stream_for_frame_moving(
        moving, header.screen_w, header.screen_h, stream_keyframe);
    if (encoding.av1_stream == nullptr && tiles.empty()) {
      // Pinned to the stream but no encoder is available (or the policy is
      // not engaged): a complete tile keyframe is the fallback picture.
      keyframe = true;
      header.flags = protocol::kFrameFlagKeyframe;
      build_changed_tiles(pixels, stride, width_, height_, tile,
                          previous_.data(), keyframe, nullptr,
                          /*force_opaque=*/true,
                          quality_change_threshold(options_.change_threshold),
                          tiles);
    }
    // Same counters as the DXGI path: this backend reads the whole bitmap and
    // compares every tile, so the scan equals the screen unless the frame is
    // a keyframe (which marks tiles dirty without comparing) or came from the
    // stream encoder (which skips the diff).
    {
      const uint32_t tiles_on_screen = total_tiles(width_, height_, tile);
      const bool compared = !stream_pinned && !keyframe;
      note_tile_scan(compared ? tiles_on_screen : 0, tiles_on_screen);
    }
    // A still desktop needs no frame: the previous payload still describes it
    // pixel for pixel, and publishing an empty delta every tick made the host
    // send a packet (and walk its replay history) at the full capture rate.
    // A keyframe/refresh reads the live pixels; a viewer that lost its base
    // asks for one. While the stream is on, the encoder must still see the
    // picture, so only skip the tile path.
    if (tiles.empty() && !keyframe && encoding.av1_stream == nullptr &&
        !had_refresh) {
      return;
    }
    if (keyframe) {
      trigger_ = capture_trigger::keyframe;
    } else if (encoding.av1_stream != nullptr) {
      trigger_ = capture_trigger::stream;
    }
    encoding.av1_stream_keyframe = stream_keyframe;
    encoding.av1_stream_qp = quality_av1_qp_stream();
    encoding.stream_only = stream_only_mode();
    std::vector<uint8_t> av1_payload;
    bool av1_only = false;
    bool held = false;

    std::vector<uint8_t> payload;
    std::string err;
    const uint64_t encode_start_us = epoch_us();
    if (!encode_capture_frame(header, tiles, encoding, pixels, stride, payload,
                           &av1_payload, err, &av1_only, &held)) return;
    const uint64_t encode_end_us = epoch_us();
    note_build_time(static_cast<uint64_t>(
        std::chrono::duration_cast<std::chrono::microseconds>(
            std::chrono::steady_clock::now() - build_start)
            .count()));

    const uint32_t published_seq =
        publish_capture_seq(frame_seq, payload, av1_payload);
    auto frame = std::make_shared<captured_frame>();
    frame->seq = published_seq;
    frame->ts_us = epoch_us();
    frame->capture_start_us = capture_start_us_;
    frame->capture_done_us = capture_done_us_;
    frame->encode_start_us = encode_start_us;
    frame->encode_end_us = encode_end_us;
    frame->trigger = trigger_;
    frame->trigger_us = trigger_us_;
    frame->keyframe = keyframe;
    frame->width = width_;
    frame->height = height_;
    frame->tile_w = tile;
    frame->tile_h = tile;
    frame->codec = header.codec;
    frame->payload = std::move(payload);
    frame->av1_payload = std::move(av1_payload);
    frame->av1_only = av1_only;
    last_publish_ = std::chrono::steady_clock::now();
    publish(std::move(frame));
    have_previous_ = true;
  }

  void update_cursor() {
    if (!cursor_gate_.should_poll()) return;
    CURSORINFO info{};
    info.cbSize = sizeof(info);
    if (!GetCursorInfo(&info)) return;

    cursor_snapshot snapshot;
    snapshot.valid = true;
    snapshot.x = info.ptScreenPos.x;
    snapshot.y = info.ptScreenPos.y;
    snapshot.serial = static_cast<uint32_t>(
        reinterpret_cast<uintptr_t>(info.hCursor) & 0xffffffffu);
    if ((info.flags & CURSOR_SHOWING) != 0 && info.hCursor != nullptr) {
      // The cursor bitmap only depends on the handle, not its position. It
      // used to be redrawn (two DIBs + DrawIconEx) on every captured frame,
      // which on a Windows 7 VM cost more than the encode itself and capped
      // the capture at ~11 fps. Reuse the bitmap for the same handle.
      if (snapshot.serial != cursor_bitmap_serial_ ||
          cursor_bitmap_.rgba.empty()) {
        draw_cursor(info.hCursor, cursor_bitmap_);
        cursor_bitmap_serial_ = snapshot.serial;
      }
      snapshot.width = cursor_bitmap_.width;
      snapshot.height = cursor_bitmap_.height;
      snapshot.hotspot_x = cursor_bitmap_.hotspot_x;
      snapshot.hotspot_y = cursor_bitmap_.hotspot_y;
      snapshot.rgba = cursor_bitmap_.rgba;
    } else {
      // Windows clears CURSOR_SHOWING for the whole desktop while a page holds
      // a pointer lock, but the host pointer keeps moving. A visible shape is
      // what makes the session layer send `cursor-position`; a blank 1x1
      // cursor keeps the viewer's remote cursor following the host pointer
      // instead of freezing the moment the lock starts (X11 reports its
      // blank cursor in the same situation).
      snapshot.serial = blank_cursor_shape(
          snapshot.width, snapshot.height, snapshot.hotspot_x,
          snapshot.hotspot_y, snapshot.rgba);
    }
    cursor_gate_.note_published();
    set_cursor(std::move(snapshot));
  }

  static void draw_cursor(HCURSOR cursor, cursor_snapshot& snapshot) {
    ICONINFO icon{};
    if (!GetIconInfo(cursor, &icon)) return;

    const int width = GetSystemMetrics(SM_CXCURSOR);
    const int height = GetSystemMetrics(SM_CYCURSOR);
    if (width <= 0 || height <= 0) return;

    BITMAPINFO bitmap_info{};
    bitmap_info.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    bitmap_info.bmiHeader.biWidth = width;
    bitmap_info.bmiHeader.biHeight = -height;
    bitmap_info.bmiHeader.biPlanes = 1;
    bitmap_info.bmiHeader.biBitCount = 32;
    bitmap_info.bmiHeader.biCompression = BI_RGB;

    HDC dc = CreateCompatibleDC(nullptr);
    void* image_bits = nullptr;
    void* mask_bits = nullptr;
    HBITMAP image = CreateDIBSection(dc, &bitmap_info, DIB_RGB_COLORS,
                                     &image_bits, nullptr, 0);
    HBITMAP mask = CreateDIBSection(dc, &bitmap_info, DIB_RGB_COLORS, &mask_bits,
                                    nullptr, 0);
    if (dc == nullptr || image == nullptr || mask == nullptr ||
        image_bits == nullptr || mask_bits == nullptr) {
      if (image != nullptr) DeleteObject(image);
      if (mask != nullptr) DeleteObject(mask);
      if (dc != nullptr) DeleteDC(dc);
      return;
    }

    const std::size_t bytes = static_cast<std::size_t>(width) * height * 4;
    std::memset(image_bits, 0, bytes);
    std::memset(mask_bits, 0, bytes);
    HGDIOBJ previous = SelectObject(dc, image);
    DrawIconEx(dc, 0, 0, cursor, width, height, 0, nullptr, DI_IMAGE);
    SelectObject(dc, mask);
    DrawIconEx(dc, 0, 0, cursor, width, height, 0, nullptr, DI_MASK);
    SelectObject(dc, previous);

    const uint8_t* image_pixels = static_cast<const uint8_t*>(image_bits);
    const uint8_t* mask_pixels = static_cast<const uint8_t*>(mask_bits);
    snapshot.rgba.resize(bytes);
    for (std::size_t i = 0; i < static_cast<std::size_t>(width) * height; ++i) {
      // DI_MASK paints white where the icon is transparent.
      const bool transparent =
          (mask_pixels[i * 4] | mask_pixels[i * 4 + 1] |
           mask_pixels[i * 4 + 2]) != 0;
      snapshot.rgba[i * 4 + 0] = image_pixels[i * 4 + 2];
      snapshot.rgba[i * 4 + 1] = image_pixels[i * 4 + 1];
      snapshot.rgba[i * 4 + 2] = image_pixels[i * 4 + 0];
      snapshot.rgba[i * 4 + 3] = transparent ? 0 : 255;
    }
    snapshot.width = static_cast<uint16_t>(width);
    snapshot.height = static_cast<uint16_t>(height);
    snapshot.hotspot_x = static_cast<uint16_t>(icon.xHotspot);
    snapshot.hotspot_y = static_cast<uint16_t>(icon.yHotspot);

    DeleteObject(image);
    DeleteObject(mask);
    DeleteDC(dc);
    if (icon.hbmColor != nullptr) DeleteObject(icon.hbmColor);
    if (icon.hbmMask != nullptr) DeleteObject(icon.hbmMask);
  }

  capture_options options_;
  remote_cursor_gate cursor_gate_;
  uint64_t capture_start_us_ = 0;
  uint64_t capture_done_us_ = 0;
  uint64_t trigger_us_ = 0;
  capture_trigger trigger_ = capture_trigger::timer;
  std::chrono::steady_clock::time_point last_publish_{};
  HDC screen_dc_ = nullptr;
  HDC mem_dc_ = nullptr;
  HBITMAP bitmap_ = nullptr;
  HGDIOBJ old_bitmap_ = nullptr;
  void* bits_ = nullptr;
  /// Last cursor bitmap drawn, keyed by the cursor handle. The bitmap does not
  /// change when the pointer moves; redrawing it per frame was a measurable
  /// capture-rate cost on Windows 7.
  uint32_t cursor_bitmap_serial_ = 0;
  cursor_snapshot cursor_bitmap_;
  int x_ = 0;
  int y_ = 0;
  uint16_t width_ = 0;
  uint16_t height_ = 0;
  std::vector<uint8_t> previous_;
  mutable std::mutex pixels_mutex_;
  bool have_previous_ = false;
  std::chrono::steady_clock::time_point last_full_{};
  std::thread thread_;
};

}  // namespace

std::unique_ptr<capture_source> make_windows_gdi_capture(
    const capture_options& options) {
  return std::unique_ptr<capture_source>(new gdi_capture(options));
}

}  // namespace molink

#else

namespace molink {
std::unique_ptr<capture_source> make_windows_gdi_capture(
    const capture_options&) {
  return nullptr;
}
}  // namespace molink

#endif
