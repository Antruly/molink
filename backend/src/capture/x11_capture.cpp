#include "capture/capture.h"

#if MOLINK_HAVE_X11

#include <X11/Xlib.h>
#include <X11/Xutil.h>
#include <X11/extensions/XShm.h>

#include <sys/ipc.h>
#include <sys/shm.h>

#include <cerrno>
#include <dlfcn.h>

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <future>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "platform/damage_region.h"
#include "platform/display_layout.h"
#include "platform/x11_damage.h"
#include "platform/x11_threads.h"
#include "platform/x11_ledger.h"
#include "capture/remote_cursor_gate.h"
#include "capture/frame_encode.h"
#include "capture/frame_schedule.h"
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

int ignore_x_error(Display*, XErrorEvent*) { return 0; }

/// How long a still desktop may go without a screen read even when the damage
/// watch reports nothing. A missed event or a compositor that forgets to report
/// then costs one second of staleness instead of a frozen picture; while a
/// viewer is attached it doubles as the keepalive cadence for a stream with
/// nothing new in it. The pointer is not part of this: it is read on its own
/// cadence below, so a still screen does not freeze the viewer's cursor.
constexpr std::chrono::milliseconds kStaticGrabGap(1000);

/// The pointer is not part of the captured picture, so it keeps its own
/// cadence. XQueryPointer is one round trip with no image attached and runs on
/// the loop's wait slices; the shape still comes from XFixes at kCursorShapeGap,
/// because that call allocates and copies every pixel of the cursor. Without
/// this split a still desktop, which samples the screen once a second, moved the
/// viewer's cursor in one-second steps.
constexpr std::chrono::milliseconds kCursorPollGap(33);
constexpr std::chrono::milliseconds kCursorShapeGap(100);

uint32_t swap32(uint32_t v) {
  return (v >> 24) | ((v >> 8) & 0x0000ff00u) | ((v << 8) & 0x00ff0000u) |
         (v << 24);
}

/// XFixesCursorImage. As with the XRandR entry points, the runtime library is
/// present on every desktop but the development headers often are not.
struct xfixes_cursor_image {
  short x;
  short y;
  unsigned short width;
  unsigned short height;
  unsigned short xhot;
  unsigned short yhot;
  unsigned long cursor_serial;
  unsigned long* pixels;
  unsigned long atom_name;
  unsigned long cursor_name;
};

/// XRRMonitorInfo from <X11/extensions/Xrandr.h>. The runtime library is
/// ubiquitous but the development headers are not always installed, so the
/// two entry points are resolved dynamically and the layout is declared here.
struct xrr_monitor_info {
  Atom name;
  Bool primary;
  Bool automatic;
  int noutput;
  int x;
  int y;
  int width;
  int height;
  int mwidth;
  int mheight;
  unsigned long* outputs;  // RROutput*
};

uint8_t extract_channel(uint32_t pixel, unsigned long mask) {
  if (mask == 0) return 0;
  unsigned shift = 0;
  while (shift < 32 && ((mask >> shift) & 1u) == 0) ++shift;
  const uint32_t field = mask >> shift;
  const uint32_t value = (pixel & mask) >> shift;
  if (field == 0xffu) return static_cast<uint8_t>(value);
  return static_cast<uint8_t>((value * 255u + field / 2u) / field);
}

/// Convert an XImage to tightly packed BGRA, top-down.
bool convert_to_bgra(XImage* image, std::vector<uint8_t>& out,
                     std::string& err) {
  const int width = image->width;
  const int height = image->height;
  if (width <= 0 || height <= 0) {
    err = "X image has no pixels";
    return false;
  }

  const int bpp = image->bits_per_pixel;
  const bool little_endian = image->byte_order == LSBFirst;
  const unsigned long rmask = image->red_mask ? image->red_mask : 0x00ff0000ul;
  const unsigned long gmask = image->green_mask ? image->green_mask : 0x0000ff00ul;
  const unsigned long bmask = image->blue_mask ? image->blue_mask : 0x000000fful;

  out.resize(static_cast<std::size_t>(width) * height * 4);

  // The common X11 case: depth 24 stored as 32-bit BGRA on little-endian.
  const bool packed_bgra = bpp == 32 && little_endian &&
                           bmask == 0x000000fful && gmask == 0x0000ff00ul &&
                           rmask == 0x00ff0000ul;
  if (packed_bgra) {
    for (int y = 0; y < height; ++y) {
      const uint8_t* src =
          reinterpret_cast<const uint8_t*>(image->data) +
          static_cast<std::size_t>(y) * image->bytes_per_line;
      uint8_t* dst = out.data() + static_cast<std::size_t>(y) * width * 4;
      for (int x = 0; x < width; ++x) {
        dst[x * 4 + 0] = src[x * 4 + 0];
        dst[x * 4 + 1] = src[x * 4 + 1];
        dst[x * 4 + 2] = src[x * 4 + 2];
        dst[x * 4 + 3] = 255;
      }
    }
    return true;
  }

  auto read_pixel = [bpp, little_endian](const uint8_t* p) -> uint32_t {
    if (bpp == 32) {
      uint32_t value = 0;
      std::memcpy(&value, p, 4);
      return little_endian ? value : swap32(value);
    }
    if (bpp == 24) {
      return little_endian
                 ? (static_cast<uint32_t>(p[0]) |
                    (static_cast<uint32_t>(p[1]) << 8) |
                    (static_cast<uint32_t>(p[2]) << 16))
                 : ((static_cast<uint32_t>(p[0]) << 16) |
                    (static_cast<uint32_t>(p[1]) << 8) |
                    static_cast<uint32_t>(p[2]));
    }
    if (bpp == 16) {
      return little_endian
                 ? (static_cast<uint32_t>(p[0]) |
                    (static_cast<uint32_t>(p[1]) << 8))
                 : ((static_cast<uint32_t>(p[0]) << 8) |
                    static_cast<uint32_t>(p[1]));
    }
    return 0;
  };

  const int bytes_per_pixel = (bpp + 7) / 8;
  for (int y = 0; y < height; ++y) {
    const uint8_t* row = reinterpret_cast<const uint8_t*>(image->data) +
                         static_cast<std::size_t>(y) * image->bytes_per_line;
    uint8_t* dst = out.data() + static_cast<std::size_t>(y) * width * 4;
    for (int x = 0; x < width; ++x) {
      const uint32_t pixel =
          read_pixel(row + static_cast<std::size_t>(x) * bytes_per_pixel);
      dst[x * 4 + 0] = extract_channel(pixel, bmask);
      dst[x * 4 + 1] = extract_channel(pixel, gmask);
      dst[x * 4 + 2] = extract_channel(pixel, rmask);
      dst[x * 4 + 3] = 255;
    }
  }
  return true;
}

class x11_capture final : public capture_base {
 public:
  explicit x11_capture(const capture_options& options)
      : capture_base(options.fps),
        options_(options),
        cursor_gate_(options.show_remote_cursor) {}
  ~x11_capture() override { stop(); }

  bool start(std::string& err) override {
    if (running_.load()) return true;

    std::promise<std::string> ready;
    std::future<std::string> status = ready.get_future();
    running_.store(true);
    thread_ = std::thread([this, &ready] { thread_main(ready); });

    // XOpenDisplay can block or fail; do not report success until the capture
    // thread has a display and an image buffer.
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

  std::string backend() const override {
    return use_shm_.load() ? "x11-shm" : "x11";
  }

  /// Which way this source notices change, mirrored to /api/stats. Unknown
  /// until the thread has tried to open the damage watch.
  std::string damage_mode() const override {
    switch (damage_mode_.load()) {
      case 2:
        return "xcb";
      case 1:
        return "timer-only";
      default:
        return std::string();
    }
  }

  bool is_real() const override { return true; }
  bool remote_cursor() const override { return cursor_gate_.enabled(); }
  void set_show_remote_cursor(bool enabled) override {
    cursor_gate_.set_enabled(enabled);
  }

  std::vector<display_info> displays() const override {
    std::lock_guard<std::mutex> lock(displays_mutex_);
    return displays_;
  }

  int current_display() const override { return display_index_.load(); }

  display_info current_display_info() const override {
    std::lock_guard<std::mutex> lock(displays_mutex_);
    const int index = display_index_.load();
    if (index >= 0 && index < static_cast<int>(displays_.size())) {
      return displays_[index];
    }
    return display_info{};
  }

  bool select_display(int index) override {
    std::lock_guard<std::mutex> lock(displays_mutex_);
    if (index < 0 || index >= static_cast<int>(displays_.size())) return false;
    requested_display_.store(index);
    return true;
  }

  bool copy_pixels(std::vector<uint8_t>& out, int& width,
                   int& height) override {
    std::lock_guard<std::recursive_mutex> lock(pixels_mutex_);
    if (frame_.empty() || width_ == 0 || height_ == 0) return false;
    out = frame_;
    width = width_;
    height = height_;
    return true;
  }

 private:
  void thread_main(std::promise<std::string>& ready) {
    std::string err;
    if (!open_display(err) || !setup_image(err)) {
      teardown();
      running_.store(false);
      ready.set_value(err.empty() ? "could not set up X11 capture" : err);
      return;
    }
    ready.set_value(std::string());

    // Optional: the damage subscription that lets a still desktop cost no
    // screen reads. It runs on its own xcb connection so the capture Display
    // stays request/reply (issue #628). Failure only means the loop keeps
    // sampling on its timer, so it is logged, not fatal.
    {
      // `MOLINK_CAPTURE_DAMAGE=0` forces the timer path. It exists so the two
      // behaviours can be compared on one binary (and so a machine with a
      // compositor that reports damage badly has a way out).
      const char* requested = std::getenv("MOLINK_CAPTURE_DAMAGE");
      const bool disabled =
          requested != nullptr && std::string(requested) == "0";
      std::string damage_error;
      const char* requested_display = std::getenv("MOLINK_DISPLAY");
      const bool watched =
          !disabled &&
          damage_watch_.open(requested_display, static_cast<uint32_t>(root_),
                             damage_error);
      if (disabled) damage_error = "disabled by MOLINK_CAPTURE_DAMAGE=0";
      damage_mode_.store(watched ? 2 : 1);
      diag().log(diag_level::info, "capture.damage",
                 watched ? "xcb" : "timer-only",
                 watched ? std::vector<diag_field>{}
                         : std::vector<diag_field>{
                               {"reason", damage_error}});
    }

    // Absolute-deadline pacing: the period is the target interval, not the
    // interval plus this frame's encode time.
    const auto now_us = [] {
      return static_cast<int64_t>(
          std::chrono::duration_cast<std::chrono::microseconds>(
              std::chrono::steady_clock::now().time_since_epoch())
              .count());
    };
    const auto frame_interval_us = [this]() -> int64_t {
      return 1000000 / (std::max)(1, pacing_target_fps());
    };
    // Cadence while the desktop is not changing. A viewer is attached (without
    // one the loop sleeps below), so the screen still has to be sampled to
    // notice when it starts moving; 10 Hz costs one grab and one tile diff,
    // and the sample that finds a change puts the loop straight back on the
    // target rate.
    const auto idle_interval_us = [&frame_interval_us]() -> int64_t {
      return (std::max)(frame_interval_us(), static_cast<int64_t>(100000));
    };
    frame_schedule schedule;
    std::string last_error;
    bool idle_sampling = false;

    // Publish one keyframe immediately: it gives the welcome message and
    // /api/info a real screen size before any client asks for pixels.
    keyframe_requested_.store(true);
    trigger_ = capture_trigger::initial;
    trigger_us_ = epoch_us();
    bool produced = false;
    capture_full(true, last_error, produced);
    schedule.reset(now_us(), frame_interval_us());
    auto last_full = std::chrono::steady_clock::now();
    auto last_capture = std::chrono::steady_clock::now();
    auto next_display_poll = std::chrono::steady_clock::now();

    while (running_.load()) {
      // XRandR reports hotplug, rotation and mode changes live, but the root
      // geometry only changes for some of them (a rearrangement can leave it
      // identical). Compare the monitor list once a second so the clients hear
      // about every change, not only the ones that reach the capture path.
      const auto poll_now = std::chrono::steady_clock::now();
      if (poll_now >= next_display_poll) {
        next_display_poll = poll_now + std::chrono::seconds(1);
        poll_displays();
      }

      if (!active_.load()) {
        std::this_thread::sleep_for(std::chrono::milliseconds(200));
        idle_sampling = false;
        schedule.reset(now_us(), frame_interval_us());
        last_capture = std::chrono::steady_clock::now();
        continue;
      }

      const int requested_display = requested_display_.exchange(-1);
      if (requested_display >= 0 &&
          requested_display != display_index_.load()) {
        std::string switch_error;
        if (apply_display(requested_display, switch_error)) {
          keyframe_requested_.store(true);
          last_full = std::chrono::steady_clock::now();
          last_capture = last_full;
          bool switched = false;
          capture_full(true, switch_error, switched);
          if (!switch_error.empty()) {
            std::fprintf(stderr, "molink capture: display switch: %s\n",
                         switch_error.c_str());
          }
        }
      }

      // With the setting off the pointer is not reported at all, so the page
      // keeps its own immediate cursor instead of painting a delayed one.
      // Turning it off mid-session clears the viewer's stale cursor once.
      if (cursor_gate_.take_clear_needed()) {
        set_cursor(hidden_cursor_snapshot());
        have_published_cursor_ = false;
      } else if (cursor_gate_.should_poll()) {
        update_cursor();
      }

      // Wait for the next sampling slot. Input wakes the wait; the minimum gap
      // the base class enforces then decides whether this tick may grab, so a
      // key press never waits out a whole 5 fps interval.
      const int64_t wanted_interval =
          idle_sampling ? idle_interval_us() : frame_interval_us();
      if (wanted_interval != schedule.interval()) {
        schedule.set_interval(now_us(), wanted_interval);
      }
      auto deadline = std::chrono::steady_clock::time_point(
          std::chrono::microseconds(schedule.next()));
      const auto input_deadline = last_capture + kInputCaptureGap;
      if (pending_input_us() != 0 && input_deadline < deadline) {
        deadline = input_deadline;
      }
      // While the frame slot is pending, wake on the pointer cadence: the
      // viewer's cursor is drawn locally from these positions, and a still
      // desktop would otherwise only publish one per idle grab.
      const bool track_pointer = cursor_gate_.should_poll() && xfixes_available_;
      while (std::chrono::steady_clock::now() < deadline) {
        if (track_pointer) {
          const auto now = std::chrono::steady_clock::now();
          wait_until((std::min)(deadline, now + kCursorPollGap));
          poll_cursor_position();
        } else {
          wait_until(deadline);
        }
        if (input_capture_ready(last_capture)) break;
      }
      const bool input_ready = input_capture_ready(last_capture);

      capture_trigger trigger = capture_trigger::timer;
      if (stream_active()) trigger = capture_trigger::stream;
      uint64_t trigger_us = epoch_us();
      if (keyframe_requested_.load()) trigger = capture_trigger::keyframe;
      if (input_ready) note_input_trigger(trigger_us, trigger);
      trigger_ = trigger;
      trigger_us_ = trigger_us;

      // The screen is read on every slot that has something to look for, so
      // "did anything change" is the tile diff inside publish_frame(). The
      // exception is a slot the damage watch can rule out before the read:
      // nothing due, no input waiting, no damage from the server. See below.
      const bool key = keyframe_requested_.exchange(false) || !have_previous_;
      // Periodic full refresh: it hands late joiners a recent keyframe even
      // when the desktop never changes. The host can shorten it to 1 s from
      // the display settings.
      const int interval_ms =
          periodic_keyframe_ms() > 0 ? periodic_keyframe_ms() : 120000;
      const bool refresh_due = std::chrono::steady_clock::now() - last_full >
                               std::chrono::milliseconds(interval_ms);
      const bool whole = key || refresh_due;

      // Skipping a read is only safe when the server says the screen has not
      // changed since the last one. The damage watch lives on its own socket
      // (platform/x11_damage.h), so polling it costs a non-blocking read and
      // never touches libX11's event queue. One deadline-bounded read per
      // kStaticGrabGap keeps a missed event from freezing the picture: it
      // also hands the stream a keepalive frame while the desktop is still.
      damage_rect damage;
      uint32_t damage_rects = 0;
      const bool damaged = damage_watch_.available()
                               ? damage_watch_.take_damage(damage, &damage_rects)
                               : false;
      const bool static_slot =
          damage_watch_.available() && !whole && !input_ready && !damaged &&
          !tile_refresh_pending() &&
          std::chrono::steady_clock::now() - last_capture < kStaticGrabGap;
      if (static_slot) {
        video_pipeline().note_grab_skip();
        note_grab_skip();
        schedule.note_capture(now_us(), false);
        idle_sampling = true;
        continue;
      }

      // The read itself: when the server named a small region, reading that
      // region and dropping it into the last frame costs a fraction of a
      // full-screen read. Keyframes and periodic refreshes still read
      // everything, and a region that grew past the crossover goes through
      // the shared-memory full read as before.
      //
      // Damage arrives in root coordinates while the frame holds one monitor,
      // so the region is shifted into the monitor before it is clipped: a
      // change on another monitor clips to nothing and falls back to the full
      // read, which is the same read the loop did before.
      damage_rect local = damage;
      local.x -= display_x_;
      local.y -= display_y_;
      const damage_rect region =
          damaged && !whole && have_previous_ &&
                  frame_.size() == static_cast<std::size_t>(width_) * height_ * 4
              ? clamp_damage(local, width_, height_)
              : damage_rect{};
      // What the server reported, before the crossover decision: how many
      // rectangles and how much of this monitor they cover. A slot that reads
      // the whole screen because two far-apart changes were reported shows up
      // here as rects>1 with an area near the whole screen, which is the
      // difference between "damage is coarse" and "damage is missing".
      if (damaged) {
        note_damage(damage_rects, static_cast<uint64_t>(
                                       clamp_damage(local, width_, height_)
                                           .area()));
      }
      std::string grab_error;
      produced = false;
      bool ok = false;
      if (partial_grab_worthwhile(region, width_, height_)) {
        ok = capture_region(region, grab_error, produced);
        if (!ok && !grab_error.empty()) {
          // A failed partial read must not end the stream: fall back to the
          // full read this slot and let the next one try again.
          ok = capture_full(whole, grab_error, produced);
        }
      } else {
        ok = capture_full(whole, grab_error, produced);
      }
      if (ok) {
        if (whole) last_full = std::chrono::steady_clock::now();
        if (!last_error.empty()) {
          std::fprintf(stderr, "molink capture: recovered\n");
          last_error.clear();
        }
      } else if (!grab_error.empty() && grab_error != last_error) {
        // Log transitions, not every skipped frame.
        std::fprintf(stderr, "molink capture: %s\n", grab_error.c_str());
        last_error = grab_error;
      }

      // Advance the absolute deadline by one interval. If this grab overran
      // more than a full interval, note_capture restarts the grid at "now"
      // instead of replaying the missed slots, so the backlog never grows.
      schedule.note_capture(now_us(), input_ready);
      last_capture = std::chrono::steady_clock::now();
      // A sample that found nothing to send (and no stream to feed) drops the
      // loop to the idle rate until something moves.
      idle_sampling = ok && !produced && !input_ready && !stream_active();
    }

    teardown();
  }

  bool open_display(std::string& err) {
    platform::x11_call_guard xlib;
    const char* requested = std::getenv("MOLINK_DISPLAY");
    // Several X11 connections live in this process on different threads and
    // open while the others are already busy; libX11 must lock first
    // (platform/x11_threads.h).
    platform::x11_init_threads();
    display_ = XOpenDisplay(requested);
    if (display_ == nullptr) {
      err = requested != nullptr
                ? std::string("cannot open X display ") + requested
                : std::string("cannot open X display (DISPLAY is unset?)");
      return false;
    }
    platform::x11_note_display("capture", display_);
    XSetErrorHandler(&ignore_x_error);

    screen_ = DefaultScreen(display_);
    root_ = RootWindow(display_, screen_);
    visual_ = DefaultVisual(display_, screen_);
    depth_ = DefaultDepth(display_, screen_);
    use_shm_.store(XShmQueryExtension(display_) != 0);
    root_width_ = DisplayWidth(display_, screen_);
    root_height_ = DisplayHeight(display_, screen_);
    width_ = static_cast<uint16_t>(root_width_);
    height_ = static_cast<uint16_t>(root_height_);
    load_xrandr();
    enumerate_displays();
    const int wanted =
        options_.display_index >= 0 &&
                options_.display_index < static_cast<int>(displays_.size())
            ? options_.display_index
            : 0;
    std::string apply_error;
    apply_display(wanted, apply_error);
    setup_cursor();
    return width_ > 0 && height_ > 0;
  }

  void load_xrandr() {
    xrandr_lib_ = dlopen("libXrandr.so.2", RTLD_NOW | RTLD_LOCAL);
    if (xrandr_lib_ == nullptr) {
      xrandr_lib_ = dlopen("libXrandr.so", RTLD_NOW | RTLD_LOCAL);
    }
    if (xrandr_lib_ == nullptr) return;
    get_monitors_ = reinterpret_cast<decltype(get_monitors_)>(
        dlsym(xrandr_lib_, "XRRGetMonitors"));
    free_monitors_ = reinterpret_cast<decltype(free_monitors_)>(
        dlsym(xrandr_lib_, "XRRFreeMonitors"));
    if (get_monitors_ == nullptr || free_monitors_ == nullptr) {
      dlclose(xrandr_lib_);
      xrandr_lib_ = nullptr;
      get_monitors_ = nullptr;
      free_monitors_ = nullptr;
    }
  }

  struct display_probe {
    std::vector<display_info> displays;
    std::vector<display_layout_entry> layout;
  };

  /// Reads the monitor list without touching the published state, so a
  /// comparison can run cheaply and a failed probe leaves the old list alone.
  display_probe probe_displays() {
    platform::x11_call_guard xlib;
    display_probe probe;
    std::vector<display_info>& list = probe.displays;
    if (get_monitors_ != nullptr && display_ != nullptr && root_ != 0) {
      int count = 0;
      xrr_monitor_info* monitors =
          get_monitors_(display_, root_, True, &count);
      if (monitors != nullptr) {
        for (int i = 0; i < count; ++i) {
          const xrr_monitor_info& source = monitors[i];
          if (source.width <= 0 || source.height <= 0 ||
              source.width > 65535 || source.height > 65535) {
            continue;
          }
          display_info info;
          info.index = static_cast<int>(list.size());
          info.x = source.x;
          info.y = source.y;
          info.width = static_cast<uint16_t>(source.width);
          info.height = static_cast<uint16_t>(source.height);
          info.input_width = source.width;
          info.input_height = source.height;
          info.primary = source.primary != 0;
          char* atom = XGetAtomName(display_, source.name);
          if (atom != nullptr) {
            info.name = atom;
            XFree(atom);
          }
          if (info.name.empty()) {
            info.name = "Display " + std::to_string(info.index);
          }
          list.push_back(std::move(info));
        }
        free_monitors_(monitors);
      }
    }

    if (list.empty()) {
      display_info info;
      info.name = "Display 0";
      info.width = static_cast<uint16_t>(root_width_);
      info.height = static_cast<uint16_t>(root_height_);
      info.input_width = root_width_;
      info.input_height = root_height_;
      info.primary = true;
      list.push_back(std::move(info));
    }

    // Default index 0 is the primary monitor, then left-to-right/top-to-bottom.
    std::stable_sort(list.begin(), list.end(),
                     [](const display_info& a, const display_info& b) {
                       if (a.primary != b.primary) return a.primary;
                       if (a.y != b.y) return a.y < b.y;
                       return a.x < b.x;
                     });
    for (std::size_t i = 0; i < list.size(); ++i) {
      list[i].index = static_cast<int>(i);
      display_layout_entry entry;
      entry.name = list[i].name;
      entry.x = list[i].x;
      entry.y = list[i].y;
      entry.width = list[i].width;
      entry.height = list[i].height;
      entry.primary = list[i].primary;
      probe.layout.push_back(std::move(entry));
    }
    return probe;
  }

  void enumerate_displays() {
    display_probe probe = probe_displays();
    std::lock_guard<std::mutex> lock(displays_mutex_);
    displays_ = std::move(probe.displays);
    display_layout_ = std::move(probe.layout);
    have_layout_ = true;
  }

  /// Re-enumerates the monitors and, when the list differs from the published
  /// one, applies the new layout and records a notice for the session layer.
  /// Returns true when a change was applied.
  bool sync_displays(std::string& err) {
    if (display_ == nullptr) return false;
    display_probe probe = probe_displays();
    display_change_reason reason = display_change_reason::none;
    std::string previous_name;
    {
      std::lock_guard<std::mutex> lock(displays_mutex_);
      reason = have_layout_
                   ? compare_display_layouts(display_layout_, probe.layout)
                   : display_change_reason::none;
      const int previous_index = display_index_.load();
      if (previous_index >= 0 &&
          previous_index < static_cast<int>(displays_.size())) {
        previous_name = displays_[previous_index].name;
      }
      if (reason == display_change_reason::none) {
        // First observation: publish the list but do not call it a change.
        if (!have_layout_) {
          displays_ = probe.displays;
          display_layout_ = probe.layout;
          have_layout_ = true;
        }
        return false;
      }
      displays_ = probe.displays;
      display_layout_ = probe.layout;
    }

    // Keep capturing the same panel when it still exists; otherwise fall to
    // the primary one, which is what the user expects after unplugging.
    int wanted = next_display_index(probe.layout, previous_name);

    std::string apply_error;
    if (!apply_display(wanted, apply_error)) {
      err = apply_error.empty() ? "display change could not be applied"
                                : apply_error;
    }
    keyframe_requested_.store(true);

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

  /// Once-a-second cheap check. refresh_geometry() only reacts to a root size
  /// change; a rearrangement or a disabled monitor can leave the root alone.
  void poll_displays() {
    std::string err;
    if (!refresh_geometry(err)) return;
    std::string sync_error;
    sync_displays(sync_error);
    if (!sync_error.empty() && sync_error != last_display_error_) {
      std::fprintf(stderr, "molink capture: display change: %s\n",
                   sync_error.c_str());
      last_display_error_ = sync_error;
    }
  }

  bool apply_display(int index, std::string& err) {
    std::lock_guard<std::mutex> lock(displays_mutex_);
    platform::x11_call_guard xlib;
    if (index < 0 || index >= static_cast<int>(displays_.size())) return false;
    const display_info& info = displays_[index];
    display_index_.store(index);
    display_x_ = info.x;
    display_y_ = info.y;
    // Position is display-relative, so the cache that remembers what the
    // viewer already has does not survive a monitor switch.
    have_published_cursor_ = false;
    width_ = info.width;
    height_ = info.height;
    frame_.clear();
    have_previous_ = false;
    return setup_image(err);
  }

  /// libXfixes, resolved dynamically for the same reason as the cursor API
  /// below: the runtime library is everywhere, the headers are not.
  void setup_cursor() {
    platform::x11_call_guard xlib;
    void* lib = dlopen("libXfixes.so.3", RTLD_NOW | RTLD_LOCAL);
    if (lib == nullptr) return;
    auto query = reinterpret_cast<int (*)(Display*, int*, int*)>(
        dlsym(lib, "XFixesQueryExtension"));
    auto get = reinterpret_cast<xfixes_cursor_image* (*)(Display*)>(
        dlsym(lib, "XFixesGetCursorImage"));
    int event_base = 0;
    int error_base = 0;
    if (query == nullptr || get == nullptr ||
        !query(display_, &event_base, &error_base)) {
      dlclose(lib);
      return;
    }
    xfixes_lib_ = lib;
    get_cursor_image_ = get;
    xfixes_available_ = true;
  }

  void teardown_cursor() {
    platform::x11_call_guard xlib;
    if (xfixes_lib_ != nullptr) {
      dlclose(xfixes_lib_);
      xfixes_lib_ = nullptr;
    }
    get_cursor_image_ = nullptr;
    xfixes_available_ = false;
  }

  /// Refreshes the cached cursor shape. The XFixes call returns the whole image
  /// and is throttled to kCursorShapeGap; between those reads only the position
  /// changes, which is what the viewer's pointer follows.
  void refresh_cursor_shape() {
    if (!xfixes_available_) return;
    const auto now = std::chrono::steady_clock::now();
    if (cursor_shape_.valid && now - last_cursor_query_ < kCursorShapeGap) return;

    platform::x11_call_guard xlib;
    xfixes_cursor_image* image = get_cursor_image_(display_);
    last_cursor_query_ = now;
    if (image == nullptr) return;

    cursor_shape_.serial = static_cast<uint32_t>(image->cursor_serial);
    cursor_shape_.width = image->width;
    cursor_shape_.height = image->height;
    cursor_shape_.hotspot_x = image->xhot;
    cursor_shape_.hotspot_y = image->yhot;
    cursor_shape_.rgba.resize(static_cast<std::size_t>(image->width) * image->height * 4);
    for (std::size_t i = 0; i < static_cast<std::size_t>(image->width) * image->height; ++i) {
      const unsigned long pixel = image->pixels[i];  // ARGB
      cursor_shape_.rgba[i * 4 + 0] = static_cast<uint8_t>((pixel >> 16) & 0xff);
      cursor_shape_.rgba[i * 4 + 1] = static_cast<uint8_t>((pixel >> 8) & 0xff);
      cursor_shape_.rgba[i * 4 + 2] = static_cast<uint8_t>(pixel & 0xff);
      cursor_shape_.rgba[i * 4 + 3] = static_cast<uint8_t>((pixel >> 24) & 0xff);
    }
    XFree(image);
    cursor_shape_.valid = true;
  }

  /// Pointer position on the captured monitor. Root coordinates minus the
  /// monitor origin, which is what the viewer draws into; a pointer on another
  /// monitor fails the bounds check in publish_cursor() and hides the remote
  /// cursor, exactly like the XFixes image did.
  bool query_pointer(int& x, int& y) {
    if (display_ == nullptr) return false;
    platform::x11_call_guard xlib;
    Window root_return = 0;
    Window child_return = 0;
    int root_x = 0;
    int root_y = 0;
    int win_x = 0;
    int win_y = 0;
    unsigned int mask = 0;
    if (!XQueryPointer(display_, root_, &root_return, &child_return, &root_x,
                       &root_y, &win_x, &win_y, &mask)) {
      return false;
    }
    x = root_x - display_x_;
    y = root_y - display_y_;
    return true;
  }

  /// Publishes the cached shape at (x, y) when anything the viewer draws has
  /// changed. An unchanged snapshot is dropped here so the 30 Hz poll costs the
  /// session layer nothing while the pointer is parked.
  void publish_cursor(int x, int y) {
    if (!cursor_shape_.valid) return;
    if (have_published_cursor_ && x == published_x_ && y == published_y_ &&
        cursor_shape_.serial == published_serial_) {
      return;
    }
    cursor_snapshot snapshot;
    snapshot.serial = cursor_shape_.serial;
    snapshot.width = cursor_shape_.width;
    snapshot.height = cursor_shape_.height;
    snapshot.hotspot_x = cursor_shape_.hotspot_x;
    snapshot.hotspot_y = cursor_shape_.hotspot_y;
    snapshot.x = x;
    snapshot.y = y;
    snapshot.valid = x >= 0 && y >= 0 && x < width_ && y < height_;
    snapshot.rgba = cursor_shape_.rgba;
    cursor_gate_.note_published();
    set_cursor(std::move(snapshot));
    have_published_cursor_ = true;
    published_x_ = x;
    published_y_ = y;
    published_serial_ = cursor_shape_.serial;
  }

  /// One shape read plus one position read, called once per loop tick so a
  /// shape change (an I-beam over a text field) still lands even when the
  /// pointer is still.
  void update_cursor() {
    if (!cursor_gate_.should_poll() || !xfixes_available_) return;
    refresh_cursor_shape();
    int x = 0;
    int y = 0;
    if (!query_pointer(x, y)) return;
    publish_cursor(x, y);
  }

  /// Position-only poll, run from the loop's wait slices. This is the path a
  /// still desktop uses: no screen grab, no image copy, just the pointer.
  void poll_cursor_position() {
    if (!cursor_gate_.should_poll() || !xfixes_available_ ||
        !cursor_shape_.valid) {
      return;
    }
    const auto now = std::chrono::steady_clock::now();
    if (now - last_cursor_poll_ < kCursorPollGap) return;
    last_cursor_poll_ = now;
    int x = 0;
    int y = 0;
    if (!query_pointer(x, y)) return;
    publish_cursor(x, y);
  }

  bool setup_image(std::string& err) {
    platform::x11_call_guard xlib;
    teardown_image();
    have_previous_ = false;
    if (!use_shm_.load()) return true;

    image_ = XShmCreateImage(display_, visual_, depth_, ZPixmap, nullptr,
                             &shminfo_, width_, height_);
    if (image_ == nullptr) {
      use_shm_.store(false);
      err = "XShmCreateImage failed";
      return true;  // fall back to XGetImage
    }

    shminfo_.shmid = shmget(
        IPC_PRIVATE,
        static_cast<std::size_t>(image_->bytes_per_line) * image_->height,
        IPC_CREAT | 0600);
    if (shminfo_.shmid < 0) {
      teardown_image();
      use_shm_.store(false);
      err = "shmget failed";
      return true;
    }

    shminfo_.shmaddr = static_cast<char*>(shmat(shminfo_.shmid, nullptr, 0));
    if (shminfo_.shmaddr == reinterpret_cast<char*>(-1)) {
      shminfo_.shmaddr = nullptr;
      teardown_image();
      use_shm_.store(false);
      err = "shmat failed";
      return true;
    }

    shminfo_.readOnly = False;
    image_->data = shminfo_.shmaddr;
    if (!XShmAttach(display_, &shminfo_)) {
      teardown_image();
      use_shm_.store(false);
      err = "XShmAttach failed";
      return true;
    }
    XSync(display_, False);
    // The segment is released when the last attachment goes away.
    shmctl(shminfo_.shmid, IPC_RMID, nullptr);
    shm_attached_ = true;
    return true;
  }

  void teardown_image() {
    platform::x11_call_guard xlib;
    if (image_ != nullptr) {
      if (shm_attached_) {
        XShmDetach(display_, &shminfo_);
        XSync(display_, False);
        shm_attached_ = false;
      }
      // For the SHM path the data pointer belongs to the segment, not to
      // malloc; clearing it keeps XDestroyImage from freeing it.
      image_->data = nullptr;
      XDestroyImage(image_);
      image_ = nullptr;
    }
    if (shminfo_.shmaddr != nullptr) {
      shmdt(shminfo_.shmaddr);
      shminfo_.shmaddr = nullptr;
    }
    shminfo_.shmid = -1;
  }

  void teardown() {
    platform::x11_call_guard xlib;
    damage_watch_.close();
    teardown_image();
    // Xlib keeps extension close-down hooks inside the dlopen'd libraries.
    // Close the display before unloading any of them; doing it the other way
    // round makes XCloseDisplay jump into an unmapped module at exit.
    if (display_ != nullptr) {
      platform::x11_forget_display(display_);
      XCloseDisplay(display_);
      display_ = nullptr;
    }
    teardown_cursor();
    if (xrandr_lib_ != nullptr) {
      dlclose(xrandr_lib_);
      xrandr_lib_ = nullptr;
      get_monitors_ = nullptr;
      free_monitors_ = nullptr;
    }
  }

  bool refresh_geometry(std::string& err) {
    platform::x11_call_guard xlib;
    XWindowAttributes attrs;
    if (display_ == nullptr || !XGetWindowAttributes(display_, root_, &attrs)) {
      err = "XGetWindowAttributes failed";
      return false;
    }
    if (attrs.width <= 0 || attrs.height <= 0) {
      err = "root window has no area";
      return false;
    }
    if (attrs.width != root_width_ || attrs.height != root_height_) {
      root_width_ = attrs.width;
      root_height_ = attrs.height;
      std::string sync_error;
      sync_displays(sync_error);
      if (!sync_error.empty()) {
        err = sync_error;
        return false;
      }
    }
    return true;
  }

  bool grab_full(std::vector<uint8_t>& out, std::string& err) {
    platform::x11_call_guard xlib;
    if (use_shm_.load() && image_ != nullptr &&
        XShmGetImage(display_, root_, image_, display_x_, display_y_,
                     AllPlanes)) {
      return convert_to_bgra(image_, out, err);
    }

    // The SHM segment can go stale when the screen is resized or the X server
    // restarts. Drop to the portable path rather than failing the stream.
    if (use_shm_.load()) {
      use_shm_.store(false);
      teardown_image();
    }

    XImage* image = XGetImage(display_, root_, display_x_, display_y_, width_,
                              height_, AllPlanes, ZPixmap);
    if (image == nullptr) {
      err = "XGetImage failed";
      return false;
    }
    const bool ok = convert_to_bgra(image, out, err);
    XDestroyImage(image);
    return ok;
  }

  /// Reads one damaged rectangle and drops it into the frame the previous
  /// grab left behind, then publishes the usual tile diff. Only the region
  /// the server named is re-read, so the cost is proportional to what moved
  /// rather than to the screen.
  ///
  /// The shared-memory image cannot help here: XShmGetImage needs a segment
  /// the size of the read, and re-attaching one per region would cost more
  /// than the read. A plain XGetImage over the rectangle is fine while the
  /// region stays small, which is what the caller's threshold guarantees.
  bool capture_region(const damage_rect& region, std::string& err,
                      bool& produced) {
    produced = false;
    std::lock_guard<std::recursive_mutex> pixels_lock(pixels_mutex_);
    if (!refresh_geometry(err)) return false;
    if (frame_.size() != static_cast<std::size_t>(width_) * height_ * 4 ||
        !have_previous_) {
      err = "no full frame to compose a partial read into";
      return false;
    }

    platform::x11_call_guard xlib;
    capture_start_us_ = epoch_us();
    XImage* image = XGetImage(display_, root_, display_x_ + region.x,
                              display_y_ + region.y, region.width,
                              region.height, AllPlanes, ZPixmap);
    if (image == nullptr) {
      video_pipeline().note_grab(epoch_us() - capture_start_us_);
      err = "XGetImage failed for a damaged region";
      return false;
    }
    std::vector<uint8_t> patch;
    const bool converted = convert_to_bgra(image, patch, err);
    XDestroyImage(image);
    capture_done_us_ = epoch_us();
    video_pipeline().note_grab(capture_done_us_ - capture_start_us_);
    if (!converted) return false;

    // A geometry change between the refresh above and this read would show up
    // as a size mismatch rather than a truncated copy.
    if (patch.size() != static_cast<std::size_t>(region.width) * region.height *
                             4) {
      err = "partial read returned an unexpected size";
      return false;
    }
    compose_damage(frame_.data(), width_, height_, patch.data(), region);
    note_grab(false, static_cast<uint16_t>(region.width),
              static_cast<uint16_t>(region.height));
    capture_sample sample;
    sample.ts_us = epoch_us();
    sample.capture_start_us = capture_start_us_;
    sample.capture_done_us = capture_done_us_;
    sample.trigger_us = trigger_us_;
    sample.trigger = trigger_;
    sample.width = width_;
    sample.height = height_;
    sample.tile = static_cast<uint16_t>(
        std::max<int>(64, options_.tile_size == 0 ? 256 : options_.tile_size));
    sample.has_damage = true;
    sample.damage_x = region.x;
    sample.damage_y = region.y;
    sample.damage_w = region.width;
    sample.damage_h = region.height;
    sample.pixels = frame_;
    submit_sample(std::move(sample));
    produced = true;
    return true;
  }

  bool capture_full(bool keyframe, std::string& err, bool& produced) {
    produced = false;
    std::lock_guard<std::recursive_mutex> pixels_lock(pixels_mutex_);
    if (!refresh_geometry(err)) return false;

    capture_start_us_ = epoch_us();
    std::vector<uint8_t> pixels;
    if (!grab_full(pixels, err)) {
      // A failed grab still took time; counting it keeps the window honest
      // when the server stops answering.
      video_pipeline().note_grab(epoch_us() - capture_start_us_);
      return false;
    }
    capture_done_us_ = epoch_us();
    // The timer samples every slot, so this is the cost of the polling loop
    // itself (issue #628 removed damage events, which used to skip the grab
    // when nothing changed).
    video_pipeline().note_grab(capture_done_us_ - capture_start_us_);
    if (pixels.size() != static_cast<std::size_t>(width_) * height_ * 4) {
      err = "full grab returned an unexpected size";
      return false;
    }

    const bool size_changed = frame_.size() != pixels.size();
    frame_ = std::move(pixels);
    capture_done_us_ = epoch_us();
    note_grab(true, width_, height_);
    have_previous_ = true;
    capture_sample sample;
    sample.ts_us = capture_done_us_;
    sample.capture_start_us = capture_start_us_;
    sample.capture_done_us = capture_done_us_;
    sample.trigger_us = trigger_us_;
    sample.trigger = trigger_;
    sample.width = width_;
    sample.height = height_;
    sample.tile = static_cast<uint16_t>(
        std::max<int>(64, options_.tile_size == 0 ? 256 : options_.tile_size));
    sample.force_keyframe = keyframe || size_changed;
    sample.pixels = frame_;
    submit_sample(std::move(sample));
    produced = true;
    return true;
  }

  /// Publishes one grab. `produced` says a frame went out: a sample that found
  /// no changed tile (and is not a keyframe, with no stream to feed) encodes
  /// nothing and is not published -- that is also the signal the loop uses to
  /// fall back to the idle sampling rate.
  ///
  /// `region`, when set, limits the tile diff to the tiles it overlaps. A
  /// partial read only replaced those pixels, so nothing else can have
  /// changed; a full read passes nullptr and still compares every tile, which
  /// keeps the periodic refresh as the safety net for a compositor that
  /// forgets to report damage.
  bool encode_sample(const capture_sample& sample) override {
    const uint16_t width = sample.width;
    const uint16_t height = sample.height;
    const uint16_t tile =
        sample.tile != 0
            ? sample.tile
            : static_cast<uint16_t>(
                  std::max<int>(64, options_.tile_size == 0 ? 256
                                                            : options_.tile_size));
    const std::size_t stride = static_cast<std::size_t>(width) * 4;
    if (sample.pixels.size() != stride * height) return false;
    const bool keyframe =
        sample.force_keyframe || previous_.size() != sample.pixels.size();
    if (previous_.size() != sample.pixels.size()) {
      previous_.assign(sample.pixels.size(), 0);
    }

    damage_rect region;
    tile_dirty_rect dirty;
    if (!keyframe && sample.has_damage && sample.damage_w > 0 &&
        sample.damage_h > 0) {
      region.x = sample.damage_x;
      region.y = sample.damage_y;
      region.width = sample.damage_w;
      region.height = sample.damage_h;
      dirty.x = region.x;
      dirty.y = region.y;
      dirty.width = region.width;
      dirty.height = region.height;
      dirty.valid = true;
    }
    const uint32_t tiles_on_screen = total_tiles(width, height, tile);
    uint32_t scanned = 0;
    if (!keyframe) {
      scanned = dirty.valid
                    ? tiles_overlapping(region, width, height, tile)
                    : tiles_on_screen;
    }
    note_tile_scan(scanned, tiles_on_screen);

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
    if (!keyframe && tiles.empty() && !stream_active() && !had_refresh) {
      // The screen read after the pending input had nothing to send: clear it
      // the way publish() would, or the input path keeps asking for captures
      // at the minimum gap for an event the viewer already saw the result of.
      note_input_served(sample.capture_start_us);
      return true;
    }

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

    const auto build_start = std::chrono::steady_clock::now();
    const uint64_t encode_start_us = epoch_us();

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
    const bool want_secondary =
        encoding.av1_stream != nullptr && secondary_stream_possible();
    std::vector<protocol::tile_blob> tiles_backup;
    if (want_secondary) tiles_backup = tiles;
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
    std::vector<captured_frame::stream_variant> variants;
    bool secondary_keyframe = false;
    av1_stream_encoder* secondary =
        (want_secondary && av1_only)
            ? secondary_stream_encoder(secondary_keyframe)
            : nullptr;
    if (av1_only && secondary != nullptr) {
      std::vector<protocol::tile_blob> tiles_second = tiles_backup;
      encode_options second = encoding;
      second.av1_stream = secondary;
      second.av1_stream_keyframe = secondary_keyframe;
      protocol::frame_header second_header = header;
      if (secondary_keyframe) {
        second_header.flags |= protocol::kFrameFlagKeyframe;
      } else {
        second_header.flags &= ~protocol::kFrameFlagKeyframe;
      }
      std::vector<uint8_t> second_payload;
      std::vector<uint8_t> second_stream;
      std::string second_error;
      bool second_only = false;
      if (encode_capture_frame(second_header, tiles_second, second,
                               sample.pixels.data(), stride, second_payload,
                               &second_stream, second_error, &second_only) &&
          second_only && second_stream.size() > 6) {
        captured_frame::stream_variant variant;
        variant.codec = second_stream[6];
        variant.keyframe = secondary_keyframe;
        variant.payload = std::move(second_stream);
        variants.push_back(std::move(variant));
      }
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
    frame->variants = std::move(variants);
    publish(std::move(frame));
    return true;
  }

  capture_options options_;
  remote_cursor_gate cursor_gate_;
  /// Pipeline stamps for the frame currently being built on this thread.
  uint64_t capture_start_us_ = 0;
  uint64_t capture_done_us_ = 0;
  uint64_t trigger_us_ = 0;
  capture_trigger trigger_ = capture_trigger::timer;

  Display* display_ = nullptr;
  int screen_ = 0;
  Window root_ = 0;
  Visual* visual_ = nullptr;
  int depth_ = 24;
  uint16_t width_ = 0;
  uint16_t height_ = 0;
  int root_width_ = 0;
  int root_height_ = 0;
  int display_x_ = 0;
  int display_y_ = 0;

  void* xrandr_lib_ = nullptr;
  xrr_monitor_info* (*get_monitors_)(Display*, Window, Bool, int*) = nullptr;
  void (*free_monitors_)(xrr_monitor_info*) = nullptr;
  mutable std::mutex displays_mutex_;
  std::vector<display_info> displays_;
  /// Comparison state for the once-a-second hotplug check. Only the capture
  /// thread touches it (displays_ is the snapshot other threads read).
  std::vector<display_layout_entry> display_layout_;
  bool have_layout_ = false;
  std::string last_display_error_;
  std::atomic<int> display_index_{0};
  std::atomic<int> requested_display_{-1};

  XImage* image_ = nullptr;
  XShmSegmentInfo shminfo_{};
  bool shm_attached_ = false;
  std::atomic<bool> use_shm_{false};

  /// Damage subscription on its own socket (platform/x11_damage.h). Owned by
  /// the capture thread: opened in thread_main, polled in the loop, closed in
  /// teardown.
  x11_damage_watch damage_watch_;
  /// 0 = not decided yet, 1 = timer-only, 2 = xcb damage watch. Written once
  /// from the capture thread after the open attempt, read by /api/stats.
  std::atomic<int> damage_mode_{0};

  void* xfixes_lib_ = nullptr;
  xfixes_cursor_image* (*get_cursor_image_)(Display*) = nullptr;
  bool xfixes_available_ = false;
  std::chrono::steady_clock::time_point last_cursor_query_{};
  std::chrono::steady_clock::time_point last_cursor_poll_{};

  /// The cursor image last read through XFixes. Position polls reuse it, so a
  /// 30 Hz pointer costs no pixel copy.
  struct cursor_shape_cache {
    uint32_t serial = 0;
    int width = 0;
    int height = 0;
    int hotspot_x = 0;
    int hotspot_y = 0;
    std::vector<uint8_t> rgba;
    bool valid = false;
  };
  cursor_shape_cache cursor_shape_;
  /// Last snapshot handed to set_cursor(), so an unchanged pointer (or a shape
  /// refresh that found the same bitmap) does not republish.
  bool have_published_cursor_ = false;
  int published_x_ = 0;
  int published_y_ = 0;
  uint32_t published_serial_ = 0;

  std::thread thread_;

  std::vector<uint8_t> frame_;
  mutable std::recursive_mutex pixels_mutex_;
  std::vector<uint8_t> previous_;
  bool have_previous_ = false;
};

}  // namespace

std::unique_ptr<capture_source> make_x11_capture(
    const capture_options& options) {
  return std::unique_ptr<capture_source>(new x11_capture(options));
}

}  // namespace molink

#else  // !MOLINK_HAVE_X11

namespace molink {

std::unique_ptr<capture_source> make_x11_capture(const capture_options&) {
  return nullptr;
}

}  // namespace molink

#endif
