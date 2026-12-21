#include "capture/capture.h"

#if defined(_WIN32)

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include <d3d11.h>
#include <dxgi1_2.h>

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <future>
#include <mutex>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "platform/damage_region.h"
#include "platform/display_layout.h"
#include "capture/cursor_pixels.h"
#include "capture/frame_encode.h"
#include "capture/pipeline_stats.h"
#include "capture/remote_cursor_gate.h"
#include "diag_log.h"
#include "protocol/frame_packet.h"

namespace molink {
namespace {

uint64_t epoch_us() {
  using namespace std::chrono;
  return static_cast<uint64_t>(
      duration_cast<microseconds>(system_clock::now().time_since_epoch())
          .count());
}

template <typename T>
void safe_release(T*& pointer) {
  if (pointer != nullptr) {
    pointer->Release();
    pointer = nullptr;
  }
}

bool is_bgra(DXGI_FORMAT format) {
  return format == DXGI_FORMAT_B8G8R8A8_UNORM ||
         format == DXGI_FORMAT_B8G8R8A8_UNORM_SRGB;
}

class windows_capture final : public capture_base {
 public:
  explicit windows_capture(const capture_options& options)
      : capture_base(options.fps),
        options_(options),
        cursor_gate_(options.show_remote_cursor) {}
  ~windows_capture() override { stop(); }

  bool start(std::string& err) override {
    if (running_.load()) return true;
    std::promise<std::string> ready;
    std::future<std::string> status = ready.get_future();
    running_.store(true);
    thread_ = std::thread([this, &ready] { thread_main(ready); });
    const std::string init_error = status.get();
    if (!init_error.empty()) {
      running_.store(false);
      if (thread_.joinable()) thread_.join();
      err = init_error;
      return false;
    }
    start_pacing_worker();
    return true;
  }

  void stop() override {
    running_.store(false);
    notify_wake();
    if (thread_.joinable()) thread_.join();
    stop_pacing_worker();
  }

  std::string backend() const override { return "dxgi-duplication"; }
  /// DXGI hands over whole frames; what it does report is the rectangle that
  /// changed, so the tile diff only compares the tiles it touches.
  std::string damage_mode() const override { return "dxgi"; }
  bool is_real() const override { return true; }
  /// The cursor is a separate snapshot, never baked into the DXGI pixels.
  bool remote_cursor() const override { return cursor_gate_.enabled(); }
  void set_show_remote_cursor(bool enabled) override {
    cursor_gate_.set_enabled(enabled);
  }

  std::vector<display_info> displays() const override {
    std::lock_guard<std::mutex> lock(displays_mutex_);
    return displays_;
  }
  int current_display() const override { return output_index_.load(); }
  display_info current_display_info() const override {
    std::lock_guard<std::mutex> lock(displays_mutex_);
    const int index = output_index_.load();
    if (index >= 0 && index < static_cast<int>(displays_.size())) {
      return displays_[index];
    }
    return display_info{};
  }
  bool select_display(int index) override {
    std::lock_guard<std::mutex> lock(displays_mutex_);
    if (index < 0 || index >= static_cast<int>(displays_.size())) return false;
    requested_output_.store(index);
    return true;
  }

  bool copy_pixels(std::vector<uint8_t>& out, int& width,
                   int& height) override {
    std::lock_guard<std::mutex> lock(pixels_mutex_);
    if (previous_.empty() || width_ == 0 || height_ == 0) return false;
    out = previous_;
    width = width_;
    height = height_;
    return true;
  }

  bool supports_display_mode() const override { return true; }

  bool set_display_mode(uint16_t width, uint16_t height) override {
    const display_info info = current_display_info();
    if (info.name.empty() || width == 0 || height == 0) return false;
    const std::wstring device(info.name.begin(), info.name.end());
    DEVMODEW mode{};
    mode.dmSize = sizeof(mode);
    if (!EnumDisplaySettingsExW(device.c_str(), ENUM_CURRENT_SETTINGS, &mode, 0)) {
      return false;
    }
    mode.dmPelsWidth = width;
    mode.dmPelsHeight = height;
    mode.dmFields |= DM_PELSWIDTH | DM_PELSHEIGHT;
    const LONG result = ChangeDisplaySettingsExW(
        device.c_str(), &mode, nullptr, CDS_UPDATEREGISTRY, nullptr);
    return result == DISP_CHANGE_SUCCESSFUL;
  }

 private:
  void thread_main(std::promise<std::string>& ready) {
    CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    std::string err;
    if (!init_device(err) || !create_duplication(err) || !create_staging(err)) {
      teardown();
      running_.store(false);
      ready.set_value(err.empty() ? "could not initialise DXGI duplication" : err);
      CoUninitialize();
      return;
    }
    ready.set_value(std::string());

    keyframe_requested_.store(true);
    auto next_allowed = std::chrono::steady_clock::now();
    auto last_full = std::chrono::steady_clock::now();
    last_publish_ = std::chrono::steady_clock::now() - kInputCaptureGap;
    std::vector<uint8_t> pixels;
    // The last successful grab is still the current desktop whenever DXGI
    // reports no new frame. Kept for on-demand keyframes while the screen is
    // static (a new viewer, an evicted replay history or the periodic full
    // refresh must not wait for the user to move the mouse).
    bool pixels_valid = false;
    std::string last_grab_error;

    while (running_.load()) {
      // Hotplug, rotation and mode changes are not reported by DXGI; a cheap
      // once-a-second re-enumeration is the only way to notice them. It only
      // rebuilds duplication when the layout actually differs.
      if (check_displays()) {
        pixels_valid = false;
        last_full = std::chrono::steady_clock::now();
      }

      if (!active_.load()) {
        std::this_thread::sleep_for(std::chrono::milliseconds(200));
        next_allowed = std::chrono::steady_clock::now();
        continue;
      }

      const int requested_output = requested_output_.exchange(-1);
      if (requested_output >= 0 &&
          requested_output != output_index_.load()) {
        std::string switch_error;
        if (switch_output(requested_output, switch_error) &&
            create_staging(switch_error)) {
          output_index_.store(requested_output);
          keyframe_requested_.store(true);
          pixels_valid = false;
          last_full = std::chrono::steady_clock::now();
        } else {
          std::fprintf(stderr, "molink capture: display switch: %s\n",
                       switch_error.c_str());
          std::string recover_error;
          if (!switch_output(output_index_.load(), recover_error) ||
              !create_staging(recover_error)) {
            std::fprintf(stderr, "molink capture: display recovery: %s\n",
                         recover_error.c_str());
          }
        }
      }

      std::string grab_error;
      // The rectangle DXGI says changed on this frame; empty means "no
      // rectangle for this one", which the diff treats as a whole screen.
      damage_rect changed;
      const bool input_ready = input_capture_ready(last_publish_);
      const uint64_t loop_start_us = epoch_us();
      capture_start_us_ = loop_start_us;
      trigger_us_ = input_ready ? pending_input_us() : loop_start_us;
      trigger_ = input_ready ? capture_trigger::input
                             : capture_trigger::change;
      const bool got = grab(pixels, changed, grab_error);
      capture_done_us_ = epoch_us();
      // A pointer-only DXGI frame carries no pixels (LastPresentTime is zero)
      // and the cursor travels on its own channel, so the cursor snapshot is
      // read here independently of `got` -- but only while the setting is on.
      // Turning it off sends one hidden snapshot so the viewer drops the
      // cursor it was already painting.
      if (cursor_gate_.take_clear_needed()) {
        set_cursor(hidden_cursor_snapshot());
      } else if (cursor_gate_.should_poll()) {
        update_cursor();
      }
      if (got) {
        pixels_valid = true;
        last_grab_error.clear();
        const bool key = keyframe_requested_.exchange(false) || !have_previous_;
        if (key) trigger_ = capture_trigger::keyframe;
        const int interval_ms =
            periodic_keyframe_ms() > 0 ? periodic_keyframe_ms() : 120000;
        const bool refresh_due =
            std::chrono::steady_clock::now() - last_full >
            std::chrono::milliseconds(interval_ms);
        if (refresh_due) trigger_ = capture_trigger::keyframe;
        submit_frame(pixels, key || refresh_due,
                     (key || refresh_due) ? nullptr : &changed);
        have_previous_ = true;
        last_publish_ = std::chrono::steady_clock::now();
        if (key || refresh_due) last_full = std::chrono::steady_clock::now();
      } else if (grab_error == "access_lost") {
        pixels_valid = false;
        safe_release(dup_);
        safe_release(staging_);
        have_previous_ = false;
        std::this_thread::sleep_for(std::chrono::milliseconds(300));
        std::string retry_error;
        if (!create_duplication(retry_error) || !create_staging(retry_error)) {
          std::fprintf(stderr, "molink capture: %s\n", retry_error.c_str());
          std::this_thread::sleep_for(std::chrono::seconds(1));
        }
      } else if (grab_error.empty()) {
        // No frame in this slot: DXGI hands one out only when the desktop
        // changes, and a pointer-only frame travels on its own channel. The
        // slot still ran, so it is counted like a read the loop ruled out --
        // `full_grabs + rect_grabs + grab_skips` stays the slot rate on
        // Windows too, and an idle desktop shows up as skips instead of
        // looking like a capture loop that never samples.
        video_pipeline().note_grab_skip();
        note_grab_skip();
        // DXGI only hands out a frame when the desktop changes. A keyframe
        // request (new viewer, evicted history) or the periodic refresh would
        // otherwise wait forever on a static screen; the retained pixels are
        // still the current desktop because nothing changed.
        const auto now = std::chrono::steady_clock::now();
        const int interval_ms =
            periodic_keyframe_ms() > 0 ? periodic_keyframe_ms() : 120000;
        const bool refresh_due =
            now - last_full > std::chrono::milliseconds(interval_ms);
        if (pixels_valid &&
            (keyframe_requested_.load() || refresh_due)) {
          keyframe_requested_.store(false);
          trigger_ = capture_trigger::keyframe;
          trigger_us_ = epoch_us();
          capture_start_us_ = trigger_us_;
          capture_done_us_ = trigger_us_;
          submit_frame(pixels, true, nullptr);
          have_previous_ = true;
          last_publish_ = std::chrono::steady_clock::now();
          last_full = now;
        } else if (pixels_valid && stream_active()) {
          // An unchanged desktop needs no frame at all: re-encoding it every
          // tick cost tens of KB/s for nothing. A new viewer or a viewer
          // that lost its reference asks for a keyframe, which the branch
          // above answers on demand, so no static heartbeat is needed. This
          // is what makes the idle bandwidth ~0 like RustDesk.
          (void)now;
        }
      } else if (grab_error != last_grab_error) {
        // A persistent runtime failure (HDR/non-BGRA format, a lost device)
        // used to be silent and looked like a frozen picture. Log each
        // distinct error once so it reaches the core log.
        std::fprintf(stderr, "molink capture: %s\n", grab_error.c_str());
        last_grab_error = grab_error;
        std::this_thread::sleep_for(std::chrono::milliseconds(200));
      }

      const int fps = pacing_target_fps();
      next_allowed += std::chrono::milliseconds(1000 / fps);
      auto now = std::chrono::steady_clock::now();
      if (next_allowed < now) next_allowed = now;
      // Input may skip the rest of the target-fps interval, but only down to
      // the minimum gap; this is what turns a 200 ms wait at 5 fps into one
      // frame interval on the next grab.
      auto deadline = next_allowed;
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

    teardown();
    CoUninitialize();
  }

  bool init_device(std::string& err) {
    UINT flags = D3D11_CREATE_DEVICE_BGRA_SUPPORT;
    D3D_FEATURE_LEVEL level = D3D_FEATURE_LEVEL_11_0;
    HRESULT result = D3D11CreateDevice(
        nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, flags, nullptr, 0,
        D3D11_SDK_VERSION, &device_, &level, &context_);
    if (FAILED(result)) {
      result = D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_WARP, nullptr,
                                 D3D11_CREATE_DEVICE_BGRA_SUPPORT, nullptr, 0,
                                 D3D11_SDK_VERSION, &device_, &level, &context_);
    }
    if (FAILED(result) || device_ == nullptr || context_ == nullptr) {
      err = "D3D11CreateDevice failed";
      return false;
    }
    return true;
  }

  bool create_duplication(std::string& err) {
    safe_release(dup_);
    safe_release(output1_);
    safe_release(output_);
    safe_release(staging_);
    safe_release(adapter_);
    safe_release(dxgi_device_);

    if (FAILED(device_->QueryInterface(IID_IDXGIDevice,
                                       reinterpret_cast<void**>(&dxgi_device_)))) {
      err = "QueryInterface(IDXGIDevice) failed";
      return false;
    }
    if (FAILED(dxgi_device_->GetAdapter(&adapter_)) || adapter_ == nullptr) {
      err = "GetAdapter failed";
      return false;
    }
    if (!enumerate_outputs(err)) return false;

    // The first observation becomes the comparison baseline. Later
    // re-enumerations (access-lost recovery) leave it alone so the once a
    // second check can still see and announce the change.
    if (!have_layout_ && !pending_layout_.empty()) {
      display_layout_ = pending_layout_;
      have_layout_ = true;
    }

    int wanted = requested_output_.exchange(-1);
    if (wanted < 0) {
      if (!current_device_name_.empty()) {
        wanted = device_name_index(current_device_name_);
        // The panel being captured is gone: land on the primary one, not on
        // whichever output happens to be first now.
        if (wanted < 0) wanted = primary_display_index(pending_layout_);
      } else {
        // The configured default 0 means "first/primary"; with a real primary
        // flag available it must not mean "whatever EnumOutputs returned
        // first".
        wanted = options_.display_index;
        if (wanted == 0) wanted = primary_display_index(pending_layout_);
      }
    }
    if (wanted < 0 ||
        wanted >= static_cast<int>(display_dxgi_indices_.size())) {
      wanted = primary_display_index(pending_layout_);
    }
    if (!switch_output(wanted, err)) {
      const int primary = primary_display_index(pending_layout_);
      if (wanted != primary && switch_output(primary, err)) {
        wanted = primary;
      } else if (!switch_output(0, err)) {
        return false;
      } else {
        wanted = 0;
      }
    }
    output_index_.store(wanted);
    have_previous_ = false;
    return true;
  }

  struct display_probe {
    std::vector<display_info> displays;
    std::vector<UINT> dxgi_indices;
    std::vector<std::string> names;
    std::vector<display_layout_entry> layout;
  };

  /// Enumerates the adapter's outputs into a local snapshot. Does not publish
  /// anything, so a failed probe leaves the current list untouched.
  bool probe_outputs(display_probe& probe, std::string& err) {
    probe = display_probe{};
    if (adapter_ == nullptr) {
      err = "no DXGI adapter";
      return false;
    }
    for (UINT i = 0;; ++i) {
      IDXGIOutput* output = nullptr;
      const HRESULT result = adapter_->EnumOutputs(i, &output);
      if (result == DXGI_ERROR_NOT_FOUND) break;
      if (FAILED(result) || output == nullptr) break;
      DXGI_OUTPUT_DESC desc{};
      if (SUCCEEDED(output->GetDesc(&desc)) && desc.AttachedToDesktop) {
        const int width =
            desc.DesktopCoordinates.right - desc.DesktopCoordinates.left;
        const int height =
            desc.DesktopCoordinates.bottom - desc.DesktopCoordinates.top;
        if (width > 0 && height > 0 && width <= 65535 && height <= 65535) {
          display_info info;
          info.index = static_cast<int>(probe.displays.size());
          info.x = desc.DesktopCoordinates.left;
          info.y = desc.DesktopCoordinates.top;
          info.width = static_cast<uint16_t>(width);
          info.height = static_cast<uint16_t>(height);
          info.input_width = width;
          info.input_height = height;
          // "Primary" is a system-wide property, not a position in the
          // enumeration. GetMonitorInfoW is the only reliable source (the
          // first output is not necessarily the primary monitor).
          MONITORINFO monitor{};
          monitor.cbSize = sizeof(monitor);
          info.primary = desc.Monitor != nullptr &&
                         GetMonitorInfoW(desc.Monitor, &monitor) &&
                         (monitor.dwFlags & MONITORINFOF_PRIMARY) != 0;
          char name[128] = {};
          WideCharToMultiByte(CP_UTF8, 0, desc.DeviceName, -1, name,
                              sizeof(name), nullptr, nullptr);
          info.name = name;
          if (info.name.empty()) {
            info.name = "Display " + std::to_string(info.index);
          }
          display_layout_entry entry;
          entry.name = info.name;
          entry.x = info.x;
          entry.y = info.y;
          entry.width = info.width;
          entry.height = info.height;
          entry.rotation = static_cast<int>(desc.Rotation);
          entry.primary = info.primary;
          probe.displays.push_back(info);
          probe.layout.push_back(std::move(entry));
          probe.names.push_back(info.name);
          probe.dxgi_indices.push_back(i);
        }
      }
      output->Release();
    }
    if (probe.displays.empty()) {
      err = "no attached display output";
      return false;
    }
    return true;
  }

  bool enumerate_outputs(std::string& err) {
    display_probe probe;
    if (!probe_outputs(probe, err)) return false;
    {
      std::lock_guard<std::mutex> lock(displays_mutex_);
      displays_ = probe.displays;
      display_dxgi_indices_ = std::move(probe.dxgi_indices);
    }
    display_device_names_ = std::move(probe.names);
    pending_layout_ = std::move(probe.layout);
    return true;
  }

  int device_name_index(const std::string& name) const {
    if (name.empty()) return -1;
    for (std::size_t i = 0; i < display_device_names_.size(); ++i) {
      if (display_device_names_[i] == name) return static_cast<int>(i);
    }
    return -1;
  }

  /// Once-a-second hotplug/resize/rotate check. Returns true when the layout
  /// changed and the retained pixels can no longer be published.
  bool check_displays() {
    const auto now = std::chrono::steady_clock::now();
    if (now < next_display_check_) return false;
    next_display_check_ = now + std::chrono::seconds(1);

    display_probe probe;
    std::string probe_error;
    if (!probe_outputs(probe, probe_error)) return false;

    if (!have_layout_) {
      display_layout_ = std::move(probe.layout);
      have_layout_ = true;
      std::lock_guard<std::mutex> lock(displays_mutex_);
      displays_ = std::move(probe.displays);
      display_dxgi_indices_ = std::move(probe.dxgi_indices);
      display_device_names_ = std::move(probe.names);
      return false;
    }

    const display_change_reason reason =
        compare_display_layouts(display_layout_, probe.layout);
    if (reason == display_change_reason::none) return false;

    // Prefer the panel we are duplicating now (its index may have shifted);
    // fall back to the primary monitor when it was unplugged.
    int wanted = next_display_index(probe.layout, current_device_name_);

    {
      std::lock_guard<std::mutex> lock(displays_mutex_);
      displays_ = probe.displays;
      display_dxgi_indices_ = probe.dxgi_indices;
    }
    display_device_names_ = probe.names;
    display_layout_ = probe.layout;
    pending_layout_ = probe.layout;

    // Desktop duplication is bound to the output it was created for, so a
    // layout change needs a fresh duplication (and a staging texture at the
    // new size). Only this once-a-second path rebuilds; the frame loop never
    // re-creates it.
    std::string rebuild_error;
    bool rebuilt = switch_output(wanted, rebuild_error) &&
                   create_staging(rebuild_error);
    if (!rebuilt) {
      const int primary = primary_display_index(probe.layout);
      if (wanted != primary && switch_output(primary, rebuild_error) &&
          create_staging(rebuild_error)) {
        wanted = primary;
        rebuilt = true;
      } else if (wanted != 0 && switch_output(0, rebuild_error) &&
                 create_staging(rebuild_error)) {
        wanted = 0;
        rebuilt = true;
      }
    }
    if (rebuilt) {
      output_index_.store(wanted);
      keyframe_requested_.store(true);
    } else {
      // grab() reports access_lost on the next attempt and its recovery path
      // re-enumerates and retries; do not spin here.
      std::fprintf(stderr, "molink capture: display change: %s\n",
                   rebuild_error.c_str());
    }

    const display_info& current = probe.displays[wanted];
    display_change_notice notice;
    notice.reason = reason;
    notice.index = wanted;
    notice.width = current.width;
    notice.height = current.height;
    notice.primary = current.primary;
    notice.scale = current.scale;
    notice.displays = probe.displays;
    note_display_change(std::move(notice));

    int primary = -1;
    for (std::size_t i = 0; i < probe.displays.size(); ++i) {
      if (probe.displays[i].primary) {
        primary = static_cast<int>(i);
        break;
      }
    }
    diag().log(diag_level::info, "display.changed", std::string(),
               {{"count", std::to_string(probe.displays.size())},
                {"index", std::to_string(wanted)},
                {"primary", std::to_string(primary)},
                {"w", std::to_string(current.width)},
                {"h", std::to_string(current.height)},
                {"reason", display_change_reason_name(reason)}});
    return true;
  }

  bool switch_output(int index, std::string& err) {
    safe_release(dup_);
    safe_release(output1_);
    safe_release(output_);
    safe_release(staging_);
    if (index < 0 ||
        index >= static_cast<int>(display_dxgi_indices_.size())) {
      err = "display index out of range";
      return false;
    }
    const UINT dxgi_index = display_dxgi_indices_[index];
    if (FAILED(adapter_->EnumOutputs(dxgi_index, &output_)) ||
        output_ == nullptr) {
      err = "EnumOutputs failed";
      return false;
    }
    if (FAILED(output_->QueryInterface(IID_IDXGIOutput1,
                                       reinterpret_cast<void**>(&output1_)))) {
      err = "the output does not support desktop duplication";
      return false;
    }
    if (FAILED(output1_->DuplicateOutput(device_, &dup_)) || dup_ == nullptr) {
      err = "DuplicateOutput failed (another screen capture may be active)";
      return false;
    }

    DXGI_OUTPUT_DESC desc{};
    output_->GetDesc(&desc);
    const int width =
        desc.DesktopCoordinates.right - desc.DesktopCoordinates.left;
    const int height =
        desc.DesktopCoordinates.bottom - desc.DesktopCoordinates.top;
    if (width <= 0 || height <= 0 || width > 65535 || height > 65535) {
      err = "unexpected output size";
      return false;
    }
    width_ = static_cast<uint16_t>(width);
    height_ = static_cast<uint16_t>(height);
    if (index < static_cast<int>(display_device_names_.size())) {
      current_device_name_ = display_device_names_[index];
    }
    have_previous_ = false;
    return true;
  }

  bool create_staging(std::string& err) {
    safe_release(staging_);
    D3D11_TEXTURE2D_DESC desc{};
    desc.Width = width_;
    desc.Height = height_;
    desc.MipLevels = 1;
    desc.ArraySize = 1;
    desc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    desc.SampleDesc.Count = 1;
    desc.Usage = D3D11_USAGE_STAGING;
    desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    if (FAILED(device_->CreateTexture2D(&desc, nullptr, &staging_)) ||
        staging_ == nullptr) {
      err = "CreateTexture2D(staging) failed";
      return false;
    }
    have_previous_ = false;
    return true;
  }

  /// Reads the frame's own account of what changed. DXGI reports the rectangle
  /// that was redrawn, which is the Windows counterpart of X11 damage: the
  /// copy is still the whole texture, but the tile diff can skip everything
  /// outside it. Returns false when the frame carries no usable rectangle (a
  /// scroll reports moved rectangles instead, and the union of dirty rects
  /// there does not describe the resulting pixels) -- the caller then compares
  /// the whole screen, exactly what this path did before.
  bool frame_damage(const DXGI_OUTDUPL_FRAME_INFO& info,
                    damage_rect& changed, uint32_t* reported) {
    changed = damage_rect{};
    if (reported != nullptr) *reported = 0;
    if (dup_ == nullptr || info.TotalMetadataBufferSize == 0) return false;
    // Move and dirty rects share one metadata buffer, so it has to hold
    // whichever list is the longer one. Kept between frames: it is rewritten
    // on every call and reallocating it per frame is pure churn.
    metadata_.resize(info.TotalMetadataBufferSize);
    UINT moved_bytes = 0;
    if (FAILED(dup_->GetFrameMoveRects(
            static_cast<UINT>(metadata_.size()),
            reinterpret_cast<DXGI_OUTDUPL_MOVE_RECT*>(metadata_.data()),
            &moved_bytes))) {
      return false;
    }
    if (moved_bytes > 0) return false;
    UINT dirty_bytes = 0;
    if (FAILED(dup_->GetFrameDirtyRects(
            static_cast<UINT>(metadata_.size()),
            reinterpret_cast<RECT*>(metadata_.data()), &dirty_bytes))) {
      return false;
    }
    const UINT count = dirty_bytes / static_cast<UINT>(sizeof(RECT));
    const RECT* rects = reinterpret_cast<const RECT*>(metadata_.data());
    for (UINT i = 0; i < count; ++i) {
      changed = merge_damage(changed,
                             damage_rect{rects[i].left, rects[i].top,
                                         rects[i].right - rects[i].left,
                                         rects[i].bottom - rects[i].top});
    }
    if (reported != nullptr) *reported = count;
    return !changed.empty();
  }

  bool grab(std::vector<uint8_t>& pixels, damage_rect& changed,
            std::string& err) {
    changed = damage_rect{};
    if (dup_ == nullptr || staging_ == nullptr) {
      err = "access_lost";
      return false;
    }

    DXGI_OUTDUPL_FRAME_INFO info{};
    IDXGIResource* resource = nullptr;
    const HRESULT result = dup_->AcquireNextFrame(100, &info, &resource);
    if (result == DXGI_ERROR_WAIT_TIMEOUT) {
      err.clear();
      return false;
    }
    if (result == DXGI_ERROR_ACCESS_LOST) {
      err = "access_lost";
      return false;
    }
    if (FAILED(result) || resource == nullptr) {
      err = "AcquireNextFrame failed";
      return false;
    }

    // No usable rectangle means "compare the whole screen": frame_damage
    // leaves `changed` empty in that case. The rectangle count is what the
    // stats report as `damage_rects`: DXGI names every redrawn area, so one
    // frame's list says whether the diff was given a small corner or a set of
    // areas scattered across the screen.
    uint32_t reported_rects = 0;
    const bool have_change = frame_damage(info, changed, &reported_rects);
    if (reported_rects > 0) {
      note_damage(reported_rects, static_cast<uint64_t>(changed.area()));
    }

    // Pointer-only frames: LastPresentTime is zero, which means Windows
    // redrew the cursor and nothing else. The pointer travels on its own
    // channel, so copying and converting the desktop here would be work for
    // pixels nobody asked for. A frame that claims "no present" but still
    // carries a dirty rectangle is treated as a real change.
    if (info.LastPresentTime.QuadPart == 0 && info.AccumulatedFrames == 0 &&
        !have_change) {
      resource->Release();
      dup_->ReleaseFrame();
      err.clear();
      return false;
    }

    ID3D11Texture2D* texture = nullptr;
    const HRESULT queried = resource->QueryInterface(
        IID_ID3D11Texture2D, reinterpret_cast<void**>(&texture));
    resource->Release();
    if (FAILED(queried) || texture == nullptr) {
      dup_->ReleaseFrame();
      err = "frame is not a D3D11 texture";
      return false;
    }

    D3D11_TEXTURE2D_DESC desc{};
    texture->GetDesc(&desc);
    if (!is_bgra(desc.Format)) {
      texture->Release();
      dup_->ReleaseFrame();
      err = "unsupported desktop format (HDR or non-BGRA)";
      return false;
    }
    if (desc.Width != width_ || desc.Height != height_) {
      width_ = static_cast<uint16_t>(desc.Width);
      height_ = static_cast<uint16_t>(desc.Height);
      if (!create_staging(err)) {
        texture->Release();
        dup_->ReleaseFrame();
        return false;
      }
    }

    const auto grab_start = std::chrono::steady_clock::now();
    context_->CopyResource(staging_, texture);
    texture->Release();
    dup_->ReleaseFrame();

    D3D11_MAPPED_SUBRESOURCE mapped{};
    if (FAILED(context_->Map(staging_, 0, D3D11_MAP_READ, 0, &mapped))) {
      err = "Map(staging) failed";
      return false;
    }

    const std::size_t width = width_;
    const std::size_t height = height_;
    const std::size_t row_bytes = width * 4;
    pixels.resize(width * height * 4);
    const uint8_t* source = static_cast<const uint8_t*>(mapped.pData);
    for (std::size_t y = 0; y < height; ++y) {
      const uint8_t* row = source + y * mapped.RowPitch;
      uint8_t* out = pixels.data() + y * row_bytes;
      // One row copy instead of four byte stores per pixel; the pitch is at
      // least a row wide, so the copy never reads past the mapped texture.
      std::memcpy(out, row, row_bytes);
      // DXGI leaves alpha undefined (and the tiles are not forced opaque
      // here), so set it per pixel after the copy.
      for (std::size_t at = 3; at < row_bytes; at += 4) out[at] = 255;
    }
    context_->Unmap(staging_, 0);

    const auto grab_end = std::chrono::steady_clock::now();
    const uint64_t grab_us = static_cast<uint64_t>(
        std::chrono::duration_cast<std::chrono::microseconds>(grab_end -
                                                              grab_start)
            .count());
    video_pipeline().note_grab(grab_us);
    note_grab(true, width_, height_);
    return true;
  }

  void submit_frame(const std::vector<uint8_t>& pixels, bool keyframe,
                    const damage_rect* changed) {
    capture_sample sample;
    sample.ts_us = epoch_us();
    sample.capture_start_us = capture_start_us_;
    sample.capture_done_us = capture_done_us_;
    sample.trigger_us = trigger_us_;
    sample.trigger = trigger_;
    sample.width = width_;
    sample.height = height_;
    sample.tile = static_cast<uint16_t>(
        options_.tile_size == 0 ? 256 : options_.tile_size);
    sample.force_keyframe = keyframe;
    if (!keyframe && changed != nullptr && !changed->empty()) {
      sample.has_damage = true;
      sample.damage_x = changed->x;
      sample.damage_y = changed->y;
      sample.damage_w = changed->width;
      sample.damage_h = changed->height;
    }
    sample.pixels = pixels;
    submit_sample(std::move(sample));
  }

  bool encode_sample(const capture_sample& sample) override {
    const uint16_t width = sample.width;
    const uint16_t height = sample.height;
    const uint16_t tile =
        sample.tile != 0
            ? sample.tile
            : static_cast<uint16_t>(options_.tile_size == 0
                                        ? 256
                                        : options_.tile_size);
    const std::size_t stride = static_cast<std::size_t>(width) * 4;
    if (sample.pixels.size() != stride * height) return false;

    std::lock_guard<std::mutex> pixels_lock(pixels_mutex_);
    bool keyframe = sample.force_keyframe ||
                    previous_.size() != sample.pixels.size();
    if (previous_.size() != sample.pixels.size()) {
      previous_.assign(sample.pixels.size(), 0);
    }

    // The diff only compares the tiles DXGI says changed; a keyframe marks
    // every tile dirty without comparing any, so its scan is 0.
    tile_dirty_rect dirty;
    damage_rect changed;
    if (!keyframe && sample.has_damage && sample.damage_w > 0 &&
        sample.damage_h > 0) {
      changed.x = sample.damage_x;
      changed.y = sample.damage_y;
      changed.width = sample.damage_w;
      changed.height = sample.damage_h;
      dirty.x = changed.x;
      dirty.y = changed.y;
      dirty.width = changed.width;
      dirty.height = changed.height;
      dirty.valid = true;
    }
    const uint32_t tiles_on_screen = total_tiles(width, height, tile);
    uint32_t scanned = 0;
    if (!keyframe) {
      scanned = dirty.valid
                    ? tiles_overlapping(changed, width, height, tile)
                    : tiles_on_screen;
    }
    note_tile_scan(scanned, tiles_on_screen);

    protocol::frame_header header;
    const uint32_t frame_seq = peek_capture_seq();
    header.frame_seq = frame_seq;
    header.flags = keyframe ? protocol::kFrameFlagKeyframe
                            : protocol::kFrameFlagPartial;
    header.screen_w = width;
    header.screen_h = height;
    header.tile_w = tile;
    header.tile_h = tile;

    const auto build_start = std::chrono::steady_clock::now();
    const uint64_t encode_start_us = epoch_us();
    std::size_t served_cells = 0;
    std::vector<tile_dirty_rect> forced = take_tile_refresh(&served_cells);
    const bool had_refresh = !forced.empty();
    const tile_pack_strategy pack_strategy = tile_pack_mode();
    std::vector<protocol::tile_blob> tiles;
    build_changed_tiles(sample.pixels.data(), stride, width, height, tile,
                        previous_.data(), keyframe,
                        dirty.valid ? &dirty : nullptr,
                        /*force_opaque=*/false,
                        quality_change_threshold(options_.change_threshold),
                        tiles, had_refresh ? &forced : nullptr,
                        pack_strategy == tile_pack_strategy::cells
                            ? tile_pack_layout::cells
                            : tile_pack_layout::rects);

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
    encoding.av1_stream =
        stream_for_frame(tiles, header.screen_w, header.screen_h,
                         stream_keyframe);
    encoding.av1_stream_keyframe = stream_keyframe;
    encoding.av1_stream_qp = quality_av1_qp_stream();
    encoding.stream_only = stream_only_mode();
    std::vector<uint8_t> av1_payload;
    bool av1_only = false;
    bool held = false;

    std::vector<uint8_t> payload;
    std::string err;
    if (!encode_capture_frame(header, tiles, encoding, sample.pixels.data(),
                              stride, payload, &av1_payload, err, &av1_only,
                              &held)) {
      return false;
    }
    const uint64_t encode_end_us = epoch_us();
    note_build_time(static_cast<uint64_t>(
        std::chrono::duration_cast<std::chrono::microseconds>(
            std::chrono::steady_clock::now() - build_start)
            .count()));

    const uint32_t published_seq =
        publish_capture_seq(frame_seq, payload, av1_payload);
    auto frame = std::make_shared<captured_frame>();
    frame->seq = published_seq;
    frame->ts_us = encode_end_us;
    frame->capture_start_us = sample.capture_start_us;
    frame->capture_done_us = sample.capture_done_us;
    frame->encode_start_us = encode_start_us;
    frame->encode_end_us = encode_end_us;
    frame->trigger = sample.trigger;
    frame->trigger_us = sample.trigger_us;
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
    return true;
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
      // Reuse the bitmap for the same cursor handle; redrawing it (two DIBs +
      // DrawIconEx) on every frame is pure overhead when the pointer moves.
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
          (mask_pixels[i * 4] | mask_pixels[i * 4 + 1] | mask_pixels[i * 4 + 2]) != 0;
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

  void teardown() {
    safe_release(staging_);
    safe_release(dup_);
    safe_release(output1_);
    safe_release(output_);
    safe_release(adapter_);
    safe_release(dxgi_device_);
    safe_release(context_);
    safe_release(device_);
  }

  capture_options options_;
  remote_cursor_gate cursor_gate_;
  uint64_t capture_start_us_ = 0;
  uint64_t capture_done_us_ = 0;
  uint64_t trigger_us_ = 0;
  capture_trigger trigger_ = capture_trigger::change;
  std::chrono::steady_clock::time_point last_publish_{};
  ID3D11Device* device_ = nullptr;
  ID3D11DeviceContext* context_ = nullptr;
  IDXGIDevice* dxgi_device_ = nullptr;
  IDXGIAdapter* adapter_ = nullptr;
  IDXGIOutput* output_ = nullptr;
  IDXGIOutput1* output1_ = nullptr;
  IDXGIOutputDuplication* dup_ = nullptr;
  ID3D11Texture2D* staging_ = nullptr;
  /// Frame metadata (move + dirty rectangles) for the frame being read. Grown
  /// to the size the duplication reports and reused across frames.
  std::vector<uint8_t> metadata_;

  uint16_t width_ = 0;
  uint16_t height_ = 0;
  std::vector<uint8_t> previous_;
  mutable std::mutex pixels_mutex_;
  bool have_previous_ = false;
  /// Cached cursor bitmap for the current handle (see update_cursor).
  uint32_t cursor_bitmap_serial_ = 0;
  cursor_snapshot cursor_bitmap_;
  std::thread thread_;

  std::vector<display_info> displays_;
  std::vector<UINT> display_dxgi_indices_;
  /// UTF-8 device name per published display, parallel to displays_. Used to
  /// keep the same panel selected when indices shift after a hotplug.
  std::vector<std::string> display_device_names_;
  /// Layout from the last enumeration, for compare_display_layouts(). Only the
  /// capture thread touches it.
  std::vector<display_layout_entry> display_layout_;
  std::vector<display_layout_entry> pending_layout_;
  bool have_layout_ = false;
  std::string current_device_name_;
  std::chrono::steady_clock::time_point next_display_check_{};
  mutable std::mutex displays_mutex_;
  std::atomic<int> output_index_{0};
  std::atomic<int> requested_output_{-1};
};

}  // namespace

std::unique_ptr<capture_source> make_windows_capture(
    const capture_options& options) {
  return std::unique_ptr<capture_source>(new windows_capture(options));
}

}  // namespace molink

#else  // !_WIN32

namespace molink {
std::unique_ptr<capture_source> make_windows_capture(const capture_options&) {
  return nullptr;
}
}  // namespace molink

#endif
