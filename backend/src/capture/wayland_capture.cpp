#include "capture/capture.h"

#if MOLINK_HAVE_WAYLAND

#include <pipewire/pipewire.h>
#include <spa/param/video/format-utils.h>
#include <spa/param/video/raw-utils.h>
#include <spa/pod/builder.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <future>
#include <string>
#include <thread>
#include <vector>

#include "capture/frame_encode.h"
#include "diag_log.h"
#include "wayland/wayland_math.h"
#include "protocol/frame_packet.h"
#include "wayland/portal.h"

namespace molink {
namespace {

uint64_t epoch_us() {
  using namespace std::chrono;
  return static_cast<uint64_t>(
      duration_cast<microseconds>(system_clock::now().time_since_epoch())
          .count());
}

/// The compositor commonly hands back a padded row. Keep only the visible
/// pixels and normalise the channel order to the BGRA every encoder expects.
void copy_bgra_rows(const uint8_t* source, int stride, int width, int height,
                    uint32_t spa_format, uint8_t* destination) {
  const bool swap_red_blue = spa_format == SPA_VIDEO_FORMAT_RGBA ||
                             spa_format == SPA_VIDEO_FORMAT_RGBx;
  const bool has_alpha = spa_format == SPA_VIDEO_FORMAT_BGRA ||
                         spa_format == SPA_VIDEO_FORMAT_RGBA;
  for (int row = 0; row < height; ++row) {
    const uint8_t* input = source + static_cast<std::size_t>(row) * stride;
    uint8_t* output = destination + static_cast<std::size_t>(row) * width * 4;
    if (!swap_red_blue && has_alpha) {
      std::memcpy(output, input, static_cast<std::size_t>(width) * 4);
      continue;
    }
    for (int x = 0; x < width; ++x) {
      const uint8_t* pixel = input + x * 4;
      const wayland::bgra_pixel out = wayland::to_bgra(
          pixel[0], pixel[1], pixel[2],
          has_alpha ? pixel[3] : static_cast<uint8_t>(0xff), swap_red_blue);
      output[x * 4 + 0] = out.b;
      output[x * 4 + 1] = out.g;
      output[x * 4 + 2] = out.r;
      output[x * 4 + 3] = out.a;
    }
  }
}

}  // namespace

class wayland_capture final : public capture_base {
 public:
  explicit wayland_capture(const capture_options& options)
      : capture_base(options.fps),
        options_(options),
        show_remote_cursor_(options.show_remote_cursor) {}

  ~wayland_capture() override { stop(); }

  bool start(std::string& err) override {
    if (running_.load()) return true;
    startup_note_.clear();
    cursor_embedded_.store(false);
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
    // A start() blocked on the permission dialog must not delay shutdown for
    // the whole timeout.
    wayland::portal::instance().cancel();
    notify_wake();
    if (thread_.joinable()) thread_.join();
    stop_pacing_worker();
    teardown();
  }

  std::string backend() const override { return "wayland-portal"; }
  bool is_real() const override { return true; }
  // Reflect what SelectSources actually negotiated, not just the setting:
  // the portal may have fallen back to a hidden or omitted cursor.
  bool embedded_cursor() const override { return cursor_embedded_.load(); }
  bool remote_cursor() const override { return cursor_embedded_.load(); }
  /// The portal negotiates the cursor mode when its session starts, so a live
  /// change is stored for the next start(); the current portal stream cannot
  /// change it without a new screen-share session.
  void set_show_remote_cursor(bool enabled) override {
    show_remote_cursor_.store(enabled);
  }
  std::string startup_note() const override { return startup_note_; }

  std::vector<display_info> displays() const override {
    std::lock_guard<std::mutex> lock(display_mutex_);
    return displays_;
  }

  display_info current_display_info() const override {
    std::lock_guard<std::mutex> lock(display_mutex_);
    return display_;
  }

  int current_display() const override { return 0; }
  bool select_display(int index) override { return index == 0; }

  bool copy_pixels(std::vector<uint8_t>& out, int& width,
                   int& height) override {
    std::lock_guard<std::mutex> lock(pixels_mutex_);
    if (frame_.empty() || width_ == 0 || height_ == 0) return false;
    out = frame_;
    width = width_;
    height = height_;
    return true;
  }

 private:
  void thread_main(std::promise<std::string>& ready) {
    std::string err;
    wayland::portal& portal = wayland::portal::instance();
    portal.set_embed_cursor(show_remote_cursor_.load());
    if (!portal.start(err)) {
      running_.store(false);
      ready.set_value(err);
      return;
    }
    startup_note_ = portal.startup_note();
    cursor_embedded_.store(portal.embedded_cursor());
    const std::vector<wayland::portal_stream> streams = portal.streams();
    if (streams.empty()) {
      portal.stop();
      running_.store(false);
      ready.set_value("the portal granted no stream");
      return;
    }
    stream_ = streams.front();
    if (!connect_pipewire(err)) {
      // Nothing will consume the session: close it so the compositor stops
      // the share and the next start can ask again.
      teardown();
      portal.stop();
      running_.store(false);
      ready.set_value(err);
      return;
    }
    width_ = static_cast<uint16_t>(stream_.width);
    height_ = static_cast<uint16_t>(stream_.height);
    {
      std::lock_guard<std::mutex> lock(display_mutex_);
      display_ = display_info{};
      display_.index = 0;
      display_.name = "Wayland (portal)";
      display_.x = stream_.x;
      display_.y = stream_.y;
      display_.width = width_;
      display_.height = height_;
      display_.input_width =
          stream_.logical_width > 0 ? stream_.logical_width : stream_.width;
      display_.input_height =
          stream_.logical_height > 0 ? stream_.logical_height : stream_.height;
      display_.scale = display_scale(display_.width, display_.input_width);
      display_.primary = true;
      displays_.assign(1, display_);
    }
    ready.set_value("");

    while (running_.load()) {
      // A short iterate timeout keeps the keyframe checks alive even when the
      // compositor sends nothing (a still desktop has no new frames). The
      // PipeWire callback only copies pixels into the paced sample queue; the
      // encoder worker picks them at the waterline depth.
      if (loop_ != nullptr) {
        const int iterated = pw_loop_iterate(loop_, 20);
        // A closed stream keeps returning immediately; do not spin.
        if (iterated < 0) std::this_thread::sleep_for(std::chrono::milliseconds(20));
      }
      if (!active_.load()) continue;
      // Consume the request only while active: a viewer that joins while the
      // source is idle must still get its keyframe once it becomes active.
      if (keyframe_requested_.exchange(false)) {
        // A viewer joined or a decoder lost its reference while the screen was
        // still: resend the newest sampled pixels so the encoder produces a
        // fresh keyframe without waiting for the compositor.
        capture_sample sample;
        {
          std::lock_guard<std::mutex> lock(pixels_mutex_);
          if (!frame_.empty() && width_ > 0 && height_ > 0 &&
              frame_.size() ==
                  static_cast<std::size_t>(width_) * height_ * 4) {
            const uint64_t now_us = epoch_us();
            sample.ts_us = now_us;
            sample.capture_start_us = now_us;
            sample.capture_done_us = now_us;
            sample.trigger_us = now_us;
            sample.trigger = capture_trigger::keyframe;
            sample.width = width_;
            sample.height = height_;
            sample.tile = static_cast<uint16_t>(std::max<int>(
                64, options_.tile_size == 0 ? 256 : options_.tile_size));
            sample.force_keyframe = true;
            sample.pixels = frame_;
          }
        }
        if (!sample.pixels.empty()) {
          submit_sample(std::move(sample));
        }
      }
    }
    teardown();
  }

  bool connect_pipewire(std::string& err) {
    std::string fd_error;
    const int fd = wayland::portal::instance().open_pipewire_remote(fd_error);
    if (fd < 0) {
      err = fd_error;
      return false;
    }
    pw_init(nullptr, nullptr);
    loop_ = pw_loop_new(nullptr);
    if (loop_ == nullptr) {
      ::close(fd);
      err = "cannot create the PipeWire loop";
      return false;
    }
    context_ = pw_context_new(loop_, nullptr, 0);
    if (context_ == nullptr) {
      ::close(fd);
      err = "cannot create the PipeWire context";
      return false;
    }
    core_ = pw_context_connect_fd(context_, fd, nullptr, 0);
    if (core_ == nullptr) {
      ::close(fd);
      err = "cannot connect to the portal's PipeWire remote";
      return false;
    }

    pw_properties* properties =
        pw_properties_new(PW_KEY_MEDIA_TYPE, "Video", PW_KEY_MEDIA_CATEGORY,
                          "Capture", PW_KEY_MEDIA_ROLE, "Screen",
                          PW_KEY_APP_NAME, "moLink", nullptr);
    stream_handle_ = pw_stream_new(core_, "moLink screen", properties);
    if (stream_handle_ == nullptr) {
      err = "cannot create the PipeWire stream";
      return false;
    }
    static const pw_stream_events stream_events = {
        .version = PW_VERSION_STREAM_EVENTS,
        .state_changed = &wayland_capture::on_state_changed,
        .param_changed = &wayland_capture::on_param_changed,
        .process = &wayland_capture::on_process,
    };
    pw_stream_add_listener(stream_handle_, &stream_listener_, &stream_events,
                           this);

    uint8_t buffer[1024];
    spa_pod_builder builder = SPA_POD_BUILDER_INIT(buffer, sizeof(buffer));
    spa_rectangle default_size = SPA_RECTANGLE(1, 1);
    spa_rectangle min_size = SPA_RECTANGLE(1, 1);
    spa_rectangle max_size = SPA_RECTANGLE(16384, 16384);
    spa_fraction default_rate = SPA_FRACTION(0, 1);
    spa_fraction min_rate = SPA_FRACTION(0, 1);
    spa_fraction max_rate = SPA_FRACTION(240, 1);
    const spa_pod* params[1];
    params[0] = static_cast<spa_pod*>(spa_pod_builder_add_object(
        &builder, SPA_TYPE_OBJECT_Format, SPA_PARAM_EnumFormat,
        SPA_FORMAT_mediaType,
        SPA_POD_Id(SPA_MEDIA_TYPE_video), SPA_FORMAT_mediaSubtype,
        SPA_POD_Id(SPA_MEDIA_SUBTYPE_raw), SPA_FORMAT_VIDEO_format,
        SPA_POD_CHOICE_ENUM_Id(
            5, SPA_VIDEO_FORMAT_BGRx, SPA_VIDEO_FORMAT_BGRA,
            SPA_VIDEO_FORMAT_RGBx, SPA_VIDEO_FORMAT_RGBA,
            SPA_VIDEO_FORMAT_BGRx),
        SPA_FORMAT_VIDEO_size,
        SPA_POD_CHOICE_RANGE_Rectangle(&default_size, &min_size, &max_size),
        SPA_FORMAT_VIDEO_framerate,
        SPA_POD_CHOICE_RANGE_Fraction(&default_rate, &min_rate, &max_rate)));
    const int result = pw_stream_connect(
        stream_handle_, PW_DIRECTION_INPUT, stream_.node_id,
        static_cast<pw_stream_flags>(PW_STREAM_FLAG_AUTOCONNECT |
                                     PW_STREAM_FLAG_MAP_BUFFERS),
        params, 1);
    if (result < 0) {
      err = std::string("cannot connect the PipeWire stream: ") +
            std::strerror(-result);
      return false;
    }
    // The format arrives asynchronously. Give the compositor a moment so the
    // first published frame has the right size and stride.
    for (int i = 0; i < 250 && width_ == 0; ++i) {
      pw_loop_iterate(loop_, 20);
      if (!running_.load()) return true;
    }
    return true;
  }

  void teardown() {
    if (stream_handle_ != nullptr) {
      pw_stream_destroy(stream_handle_);
      stream_handle_ = nullptr;
    }
    if (core_ != nullptr) {
      pw_core_disconnect(core_);
      core_ = nullptr;
    }
    if (context_ != nullptr) {
      pw_context_destroy(context_);
      context_ = nullptr;
    }
    if (loop_ != nullptr) {
      pw_loop_destroy(loop_);
      loop_ = nullptr;
    }
  }

  static void on_state_changed(void* data, pw_stream_state old,
                               pw_stream_state state, const char* error) {
    (void)old;
    (void)data;
    if (state == PW_STREAM_STATE_ERROR && error != nullptr) {
      diag().log(diag_level::warn, "capture.wayland",
                 std::string("PipeWire stream error: ") + error);
      std::fprintf(stderr, "molink wayland capture: stream error: %s\n", error);
    }
  }

  static void on_param_changed(void* data, uint32_t id,
                               const struct spa_pod* param) {
    auto* self = static_cast<wayland_capture*>(data);
    if (id != SPA_PARAM_Format || param == nullptr) return;
    spa_video_info_raw info;
    if (spa_format_video_raw_parse(param, &info) < 0) return;
    self->format_ = info.format;
    if (info.size.width > 0 && info.size.height > 0) {
      const int width = static_cast<int>(info.size.width);
      const int height = static_cast<int>(info.size.height);
      std::lock_guard<std::mutex> lock(self->pixels_mutex_);
      if (width != self->width_ || height != self->height_) {
        self->width_ = static_cast<uint16_t>(width);
        self->height_ = static_cast<uint16_t>(height);
        self->have_sampled_ = false;
        self->frame_.clear();
        self->keyframe_requested_.store(true);
        std::lock_guard<std::mutex> display_lock(self->display_mutex_);
        self->display_.width = static_cast<uint16_t>(width);
        self->display_.height = static_cast<uint16_t>(height);
        if (!self->displays_.empty()) self->displays_[0] = self->display_;
      }
    }
  }

  static void on_process(void* data) {
    auto* self = static_cast<wayland_capture*>(data);
    pw_buffer* buffer = pw_stream_dequeue_buffer(self->stream_handle_);
    if (buffer == nullptr) return;
    // The compositor may deliver at the monitor rate while the target capture
    // rate is lower. Copying 33 MiB/s worth of 4K pixels for frames that will
    // never be published wastes the capture thread; keep the newest pixels at
    // the publish cadence instead. Input and keyframe requests bypass the
    // limiter so typing stays responsive.
    const auto copy_now = std::chrono::steady_clock::now();
    const bool urgent = self->keyframe_requested_.load() ||
                        self->input_priority_pending() || !self->have_sampled_;
    if (!urgent && copy_now < self->next_copy_) {
      pw_stream_queue_buffer(self->stream_handle_, buffer);
      return;
    }
    if (buffer->buffer != nullptr && buffer->buffer->n_datas > 0) {
      if (!self->active_.load()) {
        pw_stream_queue_buffer(self->stream_handle_, buffer);
        return;
      }
      self->next_copy_ =
          copy_now + std::chrono::milliseconds(1000 / self->pacing_target_fps());
      capture_sample sample;
      {
        std::lock_guard<std::mutex> lock(self->pixels_mutex_);
        spa_data& plane = buffer->buffer->datas[0];
        if (plane.data != nullptr && plane.chunk != nullptr) {
          const int width = self->width_;
          const int height = self->height_;
          if (width > 0 && height > 0) {
            const int stride = plane.chunk->stride != 0
                                   ? plane.chunk->stride
                                   : width * 4;
            const std::size_t expected =
                static_cast<std::size_t>(width) * height * 4;
            if (self->frame_.size() != expected) self->frame_.resize(expected);
            const uint8_t* source =
                static_cast<const uint8_t*>(plane.data) + plane.chunk->offset;
            const uint64_t capture_start = epoch_us();
            const auto copy_start = std::chrono::steady_clock::now();
            copy_bgra_rows(source, stride, width, height, self->format_,
                           self->frame_.data());
            const uint64_t grab_us =
                static_cast<uint64_t>(std::chrono::duration_cast<
                                          std::chrono::microseconds>(
                                          std::chrono::steady_clock::now() -
                                          copy_start)
                                          .count());
            const uint64_t capture_done = epoch_us();
            self->note_grab(true, self->width_, self->height_);
            video_pipeline().note_grab(grab_us);
            const bool keyframe = self->keyframe_requested_.exchange(false);
            const bool input = self->input_priority_pending();
            sample.ts_us = capture_done;
            sample.capture_start_us = capture_start;
            sample.capture_done_us = capture_done;
            sample.trigger_us =
                input ? self->pending_input_us() : capture_start;
            sample.trigger = input ? capture_trigger::input
                                   : (keyframe ? capture_trigger::keyframe
                                               : capture_trigger::timer);
            sample.width = static_cast<uint16_t>(width);
            sample.height = static_cast<uint16_t>(height);
            sample.tile = static_cast<uint16_t>(std::max<int>(
                64, self->options_.tile_size == 0 ? 256
                                                  : self->options_.tile_size));
            sample.force_keyframe = keyframe || !self->have_sampled_;
            sample.pixels = self->frame_;
            self->have_sampled_ = true;
            self->last_sample_ = copy_now;
          }
        }
      }
      if (!sample.pixels.empty()) self->submit_sample(std::move(sample));
    }
    pw_stream_queue_buffer(self->stream_handle_, buffer);
  }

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
    std::size_t served_cells = 0;
    std::vector<tile_dirty_rect> forced = take_tile_refresh(&served_cells);
    const bool had_refresh = !forced.empty();
    const tile_pack_strategy pack_strategy = tile_pack_mode();
    std::vector<protocol::tile_blob> tiles;
    build_changed_tiles(sample.pixels.data(), stride, width, height, tile,
                        previous_.data(), keyframe, nullptr,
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
      if (!err.empty()) {
        diag().log(diag_level::warn, "capture.wayland",
                   "frame encode failed: " + err);
        std::fprintf(stderr, "molink wayland capture: %s\n", err.c_str());
      }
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
  std::atomic<bool> show_remote_cursor_{false};
  std::atomic<bool> cursor_embedded_{false};
  std::string startup_note_;
  wayland::portal_stream stream_;
  std::thread thread_;
  pw_loop* loop_ = nullptr;
  pw_context* context_ = nullptr;
  pw_core* core_ = nullptr;
  pw_stream* stream_handle_ = nullptr;
  spa_hook stream_listener_{};
  uint32_t format_ = SPA_VIDEO_FORMAT_BGRx;
  bool have_sampled_ = false;

  mutable std::mutex pixels_mutex_;
  std::vector<uint8_t> frame_;
  /// Previous encoded picture; owned by the encoder worker.
  std::vector<uint8_t> previous_;
  uint16_t width_ = 0;
  uint16_t height_ = 0;
  std::chrono::steady_clock::time_point last_sample_{};
  std::chrono::steady_clock::time_point next_copy_{};
  mutable std::mutex display_mutex_;
  display_info display_;
  std::vector<display_info> displays_;
};

std::unique_ptr<capture_source> make_wayland_capture(
    const capture_options& options) {
  return std::make_unique<wayland_capture>(options);
}

}  // namespace molink

#else  // !MOLINK_HAVE_WAYLAND

namespace molink {

// Built without PipeWire and the portal: the factory stays declared (and
// defined here, not in capture.cpp) so the platform layer's fallback chain
// compiles unchanged and reports that this build has no Wayland source.
std::unique_ptr<capture_source> make_wayland_capture(
    const capture_options& options) {
  (void)options;
  return nullptr;
}

}  // namespace molink

#endif  // MOLINK_HAVE_WAYLAND
