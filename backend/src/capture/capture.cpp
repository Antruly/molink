#include "capture/capture.h"

#include <algorithm>
#include <cstdlib>
#include <thread>
#include <utility>

#include "diag_log.h"
#include "capture/stream_routing.h"
#include "platform/platform.h"

namespace molink {
namespace {

/// Optional tuning for the tile <-> stream hysteresis, in milliseconds.
/// Defaults match stream_policy; the environment only exists so a field
/// diagnosis can widen or shorten the dwells without a rebuild.
uint64_t env_u64(const char* name, uint64_t fallback) {
  const char* value = std::getenv(name);
  if (value == nullptr || *value == '\0') return fallback;
  char* end = nullptr;
  const unsigned long long parsed = std::strtoull(value, &end, 10);
  return end == value ? fallback : static_cast<uint64_t>(parsed);
}

double env_double(const char* name, double fallback) {
  const char* value = std::getenv(name);
  if (value == nullptr || *value == '\0') return fallback;
  char* end = nullptr;
  const double parsed = std::strtod(value, &end);
  return end == value ? fallback : parsed;
}

std::atomic<uint32_t> g_capture_seq{0};

/// Host stream encoder capabilities in one compact string for the stream
/// diagnostics (`host_caps=av1=1,h264=0,vp9=1,vp8=0`).
std::string host_caps_text() {
  bool av1 = false;
  bool h264 = false;
  bool vp9 = false;
  bool vp8 = false;
  for (const video_encoder_backend& backend : video_encoder_backends()) {
    if (!backend.available) continue;
    av1 = av1 || backend.av1_stream;
    h264 = h264 || backend.h264_stream;
    vp9 = vp9 || backend.vp9_stream;
    vp8 = vp8 || backend.vp8_stream;
  }
  char text[96] = {};
  std::snprintf(text, sizeof(text), "av1=%d,h264=%d,vp9=%d,vp8=%d",
                av1 ? 1 : 0, h264 ? 1 : 0, vp9 ? 1 : 0, vp8 ? 1 : 0);
  return text;
}

}  // namespace

void capture_base::set_active(bool active) {
  const bool was_active = active_.exchange(active);
  platform::keep_display_awake(active);
  // The thread sleeps while nobody watches, so the read age measured across
  // that gap describes the pause, not the loop. Restart it on the way back in
  // or the first poll of a new session would report a stall that never
  // happened.
  if (active && !was_active) video_pipeline().note_sampling_resumed();
}

quality_mode capture_base::auto_ladder_mode(int level) {
  static const quality_mode kLadder[kAutoLevels] = {
      quality_mode::smooth, quality_mode::balanced, quality_mode::quality,
      quality_mode::ultra, quality_mode::lossless};
  if (level < 0) level = 0;
  if (level >= kAutoLevels) level = kAutoLevels - 1;
  return kLadder[level];
}

void capture_base::note_viewer_rate(double fps, int target_fps, bool demand,
                                    uint64_t now_ms) {
  const bool auto_mode = quality_.load() == quality_mode::automatic;
  std::lock_guard<std::mutex> lock(rate_mutex_);
  const int level_before = rate_policy_.auto_level;
  // Track a *demand-aware* stall: the viewer paints far below the target while
  // the host is producing frames. A static screen sends nothing and is not a
  // stall, so it never counts here.
  if (demand && fps > 0.0 && target_fps > 0 &&
      fps < static_cast<double>(target_fps) *
                rate_quality_policy::kBehindFraction) {
    if (starved_streak_ < 1000) ++starved_streak_;
  } else {
    starved_streak_ = 0;
  }
  rate_starved_.store(starved_streak_ >= 2);
  if (!rate_policy_.note(fps, target_fps, demand, auto_mode, kAutoLevels,
                         now_ms)) {
    return;
  }
  rate_qp_offset_.store(rate_policy_.qp_offset);
  auto_level_.store(rate_policy_.auto_level);
  if (auto_mode && rate_policy_.auto_level != level_before) {
    // The whole preset moved (tile format, effort, thresholds), so the viewer
    // needs a full picture in the new look, not just a new stream keyframe.
    request_keyframe();
  } else {
    // A changed stream QP re-initialises the encoder, which forces a keyframe;
    // that is why the policy moves in steps with a dwell instead of tracking
    // every sample.
    stream_keyframe_pending_.store(true);
  }
}

void capture_base::notify_wake() {
  {
    std::lock_guard<std::mutex> lock(wake_mutex_);
    wake_pending_ = true;
  }
  wake_cv_.notify_all();
}

void capture_base::wait_until(
    std::chrono::steady_clock::time_point deadline) {
  std::unique_lock<std::mutex> lock(wake_mutex_);
  wake_cv_.wait_until(lock, deadline, [this] {
    if (!wake_pending_) return false;
    wake_pending_ = false;
    return true;
  });
}

bool capture_base::input_priority_pending() const {
  if (pending_input_us_.load() == 0) return false;
  if (viewer_pressure_.load()) return false;
  return monotonic_ms() >= switch_inhibit_until_ms_.load();
}

bool capture_base::input_capture_ready(
    std::chrono::steady_clock::time_point last_capture) const {
  if (!input_priority_pending()) return false;
  return std::chrono::steady_clock::now() - last_capture >= kInputCaptureGap;
}

void capture_base::note_input_trigger(uint64_t& trigger_us,
                                      capture_trigger& trigger) const {
  const uint64_t input_us = pending_input_us_.load();
  if (input_us == 0) return;
  trigger_us = input_us;
  trigger = capture_trigger::input;
}

int capture_base::quality_change_threshold(int configured) const {  const quality_profile profile = quality_profile_for(effective_quality());
  int value = configured;
  if (profile.minimum_change_threshold > 0) {
    value = std::max(value, profile.minimum_change_threshold);
  }
  if (profile.maximum_change_threshold > 0 && value > 0) {
    value = std::min(value, profile.maximum_change_threshold);
  }
  return value;
}

uint16_t choose_tile_size() {
  const unsigned cores = std::thread::hardware_concurrency();
  if (cores >= 8) return 128;
  if (cores >= 4) return 256;
  return 512;
}

std::shared_ptr<const captured_frame> capture_base::latest() const {
  std::lock_guard<std::mutex> lock(mutex_);
  return latest_;
}

std::shared_ptr<const captured_frame> capture_base::find(uint32_t seq) const {
  std::lock_guard<std::mutex> lock(mutex_);
  // Newest first: a client normally wants the frame right after its last one.
  for (auto it = history_.rbegin(); it != history_.rend(); ++it) {
    if ((*it)->seq == seq) return *it;
    if ((*it)->seq < seq) break;
  }
  return nullptr;
}

void capture_base::update_cell_clock(const captured_frame& frame) {
  const int cols = (static_cast<int>(frame.width) + 127) / 128;
  const int rows = (static_cast<int>(frame.height) + 127) / 128;
  if (cols <= 0 || rows <= 0) return;
  if (cols != clock_cols_ || rows != clock_rows_) {
    clock_cols_ = static_cast<uint16_t>(cols);
    clock_rows_ = static_cast<uint16_t>(rows);
    cell_clock_.assign(static_cast<std::size_t>(cols) * rows, 0);
    cell_seq_.assign(static_cast<std::size_t>(cols) * rows, 0);
  }
  auto mark = [this, cols, rows, &frame](const std::vector<uint8_t>& payload) {
    if (payload.empty()) return;
    protocol::parsed_frame parsed;
    std::string error;
    if (!protocol::parse_frame_payload(payload.data(), payload.size(), parsed,
                                       error)) {
      return;
    }
    for (const protocol::tile_view& tile : parsed.tiles) {
      if (tile.w == 0 || tile.h == 0) continue;
      const int col0 = tile.x / 128;
      const int col1 = (tile.x + tile.w - 1) / 128;
      const int row0 = tile.y / 128;
      const int row1 = (tile.y + tile.h - 1) / 128;
      for (int row = row0; row <= row1 && row < rows; ++row) {
        for (int col = col0; col <= col1 && col < cols; ++col) {
          cell_clock_[static_cast<std::size_t>(row) * cols + col] =
              frame.ts_us;
          cell_seq_[static_cast<std::size_t>(row) * cols + col] = frame.seq;
        }
      }
    }
  };
  // The base frame has the AV1 rectangles removed, so parse the patch too.
  // Otherwise a lost AV1 patch would never look stale to the clock and the
  // rectangle would stay frozen until an unrelated full keyframe.
  mark(frame.payload);
  mark(frame.av1_payload);
}

bool capture_base::tile_clock(std::vector<uint8_t>& out) {
  std::lock_guard<std::mutex> lock(mutex_);
  if (clock_cols_ == 0 || clock_rows_ == 0 || cell_clock_.empty()) return false;
  out.resize(8 + cell_clock_.size() * 8);
  auto put16 = [&out](std::size_t at, uint16_t value) {
    out[at] = static_cast<uint8_t>(value & 0xff);
    out[at + 1] = static_cast<uint8_t>(value >> 8);
  };
  put16(0, clock_cols_);
  put16(2, clock_rows_);
  put16(4, 128);
  put16(6, 0);
  for (std::size_t i = 0; i < cell_clock_.size(); ++i) {
    const uint64_t value = cell_clock_[i];
    for (int byte = 0; byte < 8; ++byte) {
      out[8 + i * 8 + byte] =
          static_cast<uint8_t>(value >> (8 * byte));
    }
  }
  return true;
}

av1_speed_sample capture_base::measure_av1_speed(int width, int height) {
  av1_encoding_settings settings;
  {
    std::lock_guard<std::mutex> lock(av1_settings_mutex_);
    settings = av1_settings_;
  }
  const av1_encoder_config config = av1_config_from_settings(settings);
  const std::string key = std::to_string(width) + "x" +
                          std::to_string(height) + "@" + config.speed + "/" +
                          std::to_string(config.threads);
  {
    std::lock_guard<std::mutex> lock(av1_speed_mutex_);
    if (key == av1_speed_key_) return av1_speed_sample_;
  }
  const av1_speed_sample sample =
      measure_av1_stream_speed(width, height, config);
  {
    std::lock_guard<std::mutex> lock(av1_speed_mutex_);
    av1_speed_key_ = key;
    av1_speed_sample_ = sample;
  }
  // One line per measured shape: it is the number behind "AV1 auto: on/off"
  // in a host log, and it is what a bug report needs to argue with.
  diag().log(diag_level::info, "video.encoder", "av1 speed",
             {{"size", key},
              {"measured", sample.measured ? "yes" : "no"},
              {"ms", std::to_string(sample.median_ms)}});
  return sample;
}

const std::vector<video_codec>& capture_base::host_fallback_ladder() {
  const bool av1_enabled = av1_enabled_.load();
  if (!host_backends_cached_) {
    // Probe the backends once on the capture thread. Availability does not
    // change frame to frame; a build with no backend at all stays empty.
    host_backends_cached_ = true;
    for (const video_encoder_backend& backend : video_encoder_backends()) {
      if (!backend.available) continue;
      host_has_av1_stream_ = host_has_av1_stream_ || backend.av1_stream;
      host_has_h264_stream_ = host_has_h264_stream_ || backend.h264_stream;
      host_has_vp9_stream_ = host_has_vp9_stream_ || backend.vp9_stream;
      host_has_vp8_stream_ = host_has_vp8_stream_ || backend.vp8_stream;
    }
    host_fallback_ladder_cache_clear_ = true;
  }
  if (host_fallback_ladder_cache_clear_ ||
      host_fallback_ladder_av1_ != av1_enabled) {
    host_fallback_ladder_av1_ = av1_enabled;
    host_fallback_ladder_cache_clear_ = false;
    video_encoder_backend caps;
    caps.available = true;
    caps.av1_stream = host_has_av1_stream_;
    caps.h264_stream = host_has_h264_stream_;
    caps.vp9_stream = host_has_vp9_stream_;
    caps.vp8_stream = host_has_vp8_stream_;
    host_fallback_ladder_cache_ =
        host_fallback_stream_ladder(av1_enabled, {caps});
  }
  return host_fallback_ladder_cache_;
}

av1_stream_encoder* capture_base::stream_for_frame(
    const std::vector<protocol::tile_blob>& tiles, int screen_w, int screen_h,
    bool& keyframe) {
  int64_t changed = 0;
  for (const auto& tile : tiles) {
    changed += static_cast<int64_t>(tile.w) * tile.h;
  }
  const double area = static_cast<double>(screen_w) * screen_h;
  const double moving = area > 0 ? static_cast<double>(changed) / area : 0.0;
  return stream_for_frame_moving(moving, screen_w, screen_h, keyframe);
}

av1_stream_encoder* capture_base::stream_for_frame_moving(
    double moving, int screen_w, int screen_h, bool& keyframe) {
  keyframe = false;
  // Field diagnosis: MOLINK_STREAM_FORCE=1 pins the stream path on so a host
  // can be checked without making the screen move.
  // Host setting: how much of the screen must move before the stream takes
  // over. Read here, on the capture thread, so the setting needs no locking.
  const double wanted_enter =
      static_cast<double>(std::clamp(stream_enter_percent_.load(), 1, 100)) /
      100.0;
  if (wanted_enter != applied_enter_fraction_) {
    applied_enter_fraction_ = wanted_enter;
    stream_policy_.set_enter_fraction(wanted_enter);
  }
  const uint64_t now = monotonic_ms();
  if (!stream_config_loaded_) {
    // Hysteresis and dwells are configuration, not magic numbers: defaults
    // live in stream_policy, the environment can override them for a field
    // diagnosis, and the effective values are logged once per source.
    stream_config_loaded_ = true;
    stream_policy_.set_exit_ratio(
        env_double("MOLINK_STREAM_EXIT_RATIO", stream_policy_.exit_ratio));
    stream_policy_.set_timing(env_u64("MOLINK_STREAM_WINDOW_MS",
                                      stream_policy_.window_ms),
                              env_u64("MOLINK_STREAM_ENTER_DWELL_MS",
                                      stream_policy_.enter_dwell_ms),
                              env_u64("MOLINK_STREAM_EXIT_DWELL_MS",
                                      stream_policy_.exit_dwell_ms),
                              env_u64("MOLINK_STREAM_COOLDOWN_MS",
                                      stream_policy_.cooldown_ms));
    switch_inhibit_ms_.store(static_cast<int>(
        env_u64("MOLINK_STREAM_INHIBIT_MS", 1500)));
    drag_hold_ms_.store(
        static_cast<int>(env_u64("MOLINK_STREAM_DRAG_HOLD_MS", 300)));
    std::fprintf(stderr,
                 "host: stream switch window=%llums enter=%.0f%% exit=%.0f%% "
                 "enter_dwell=%llums exit_dwell=%llums cooldown=%llums "
                 "inhibit=%dms drag_hold=%dms\n",
                 static_cast<unsigned long long>(stream_policy_.window_ms),
                 stream_policy_.enter_fraction * 100.0,
                 stream_policy_.exit_fraction * 100.0,
                 static_cast<unsigned long long>(
                     stream_policy_.enter_dwell_ms),
                 static_cast<unsigned long long>(stream_policy_.exit_dwell_ms),
                 static_cast<unsigned long long>(stream_policy_.cooldown_ms),
                 switch_inhibit_ms_.load(), drag_hold_ms_.load());
  }
  const bool forced = std::getenv("MOLINK_STREAM_FORCE") != nullptr;
  // The secure desktop (lock screen, UAC) is captured through the SYSTEM
  // helper at a few frames per second; its tiles never arrive in time to
  // paint, so it always uses the stream, whatever the movement rule or the
  // viewer's codec choice says.
  const bool secure_desktop = is_secure_desktop();
  // Switching is vetoed while a drag is in flight (a drag must not pay an
  // encoder restart or a full-screen keyframe) or while the transport reported
  // a refused send; those vetoes clear by deadline, so a momentary queue spike
  // does not pin the mode. An encoder over its frame budget only bars
  // *entering* the stream: leaving it is the repair, and vetoing that pinned a
  // slow encoder in "streaming" long after the screen settled.
  const bool dragging = pointer_drag_active(
      pointer_down_.load(), drag_until_ms_.load(), now);
  const bool congested = now < switch_inhibit_until_ms_.load();
  const uint64_t frame_budget = frame_budget_us(target_fps_.load());
  const bool encoder_blocked =
      stream_policy_.streaming && frame_budget > 0 &&
      build_time_us_.load() > frame_budget * 2;
  // Do not enter the stream before the supervisor has found a codec every
  // viewer can decode. The evaluation runs once a second, so a fast-moving
  // screen used to engage the policy first, fail to build an encoder, roll
  // back, wait out the cooldown and try again -- a visible switch cycle with
  // no picture behind it.
  const bool any_stream_codec =
      av1_stream_allowed_.load() || h264_stream_allowed_.load() ||
      vp9_stream_allowed_.load() || vp8_stream_allowed_.load();
  const bool cooldown_before = stream_policy_.in_cooldown(now);
  const bool allow_switch =
      stream_switch_allowed(dragging, congested, any_stream_codec,
                            stream_policy_.streaming, encoder_blocked);
  // An explicit encoder (settings "VP9" and friends) locks the stream path:
  // the movement heuristic, the drag veto, the send-backpressure veto and the
  // slow-encoder veto may not drop back to tiles. Only a codec change clears
  // the lock.
  const bool locked = stream_locked_.load();
  const bool stream_always = stream_always_.load();
  const bool stream_fallback = stream_fallback_.load();
  const bool explicit_stream =
      stream_always || now < stream_nudge_until_.load();
  bool mode_changed = false;
  const char* switch_trigger = "movement";
  // Enter the stream only when the cooldown after the previous switch (or a
  // rollback) has passed, unless a user mode/codec change overrides it. The
  // old code let `explicit_stream` bypass the cooldown, so a pinned stream
  // whose encoder could not be built did force -> rollback -> epoch++ on every
  // frame. After one encoder-less rollback the forced stream latches on tiles
  // until the allowed codec set or host settings change.
  const auto try_force_stream = [&]() -> bool {
    const bool manual = manual_switch_.exchange(false);
    if (stream_policy_.streaming) return false;
    if (manual) {
      return stream_policy_.force(true, now, /*manual=*/true);
    }
    if (!stream_force_allowed(stream_policy_.streaming,
                              stream_policy_.in_cooldown(now),
                              stream_force_latched_.load(),
                              /*manual_override=*/false)) {
      return false;
    }
    return stream_policy_.force(true, now);
  };
  // A pinned encoder forces the stream, but only after the supervisor has
  // handed this source the encoder it pinned. The lock is published before the
  // first one-second supervisor tick, and entering the stream in that gap had
  // no codec to build: every frame forced the mode on, rolled it back with
  // "no decodable codec" and bumped the epoch again, which is the switch storm
  // the codec gate above exists to prevent. The secure desktop keeps its own
  // forced entry: its helper frames are only usable through the stream.
  if (forced || secure_desktop || (locked && any_stream_codec)) {
    switch_trigger = secure_desktop ? "secure-desktop"
                                    : (locked ? "pinned-codec" : "forced");
    stream_policy_.armed = true;
    mode_changed = try_force_stream();
  } else if (stream_always && stream_fallback && active_.load()) {
    // "仅使用视频流" with the auto codec: the stream is the picture even
    // before the supervisor has a viewer plan (no hello codecs yet, a caps
    // race, or an idle viewer dropped from the registry). The capture walks
    // the host's own backend ladder below until a real plan arrives.
    //
    // Only while a viewer is watching. Every source publishes a warm-up
    // frame before anyone connects so the welcome message can report the
    // screen size; forcing the stream for that frame built a full video
    // encoder (VP9 ~40MB, three worker threads) on an idle host with the
    // default "stream" video mode and kept it allocated for the rest of the
    // process. With no viewer the stream is not being sent anywhere; the
    // first frame after a viewer joins is still published as the stream
    // because active_ turns the branch on.
    switch_trigger = "video-mode";
    stream_policy_.note(moving, now, /*allow_switch=*/false);
    stream_policy_.exiting = false;
    stream_policy_.armed = true;
    mode_changed = try_force_stream();
  } else {
    // An explicit mode request ("video encoding", a viewer picking a codec,
    // the join window, or a viewer dragging) or a starved tile path holds the
    // stream for its window. The heuristic is still fed so its 500 ms average
    // and armed flag stay warm, but it may not switch: letting the heuristic
    // exit during the join window and the nudge immediately force it back
    // produced a stream -> tile -> stream cycle every few seconds.
    //
    // An explicit nudge is the one thing allowed to enter the stream while a
    // drag is in flight (issue #177: a drag changes most of the screen, so
    // tiles are the expensive path). The drag veto still keeps the clock from
    // *leaving* the stream mid-drag, and a congested transport still vetoes
    // both directions.
    const bool starved = rate_starved_.load();
    const bool drag_override = explicit_stream && !congested;
    const bool hold_stream = (!dragging || drag_override) && !congested &&
                             any_stream_codec && (explicit_stream || starved);
    if (hold_stream) {
      switch_trigger = explicit_stream ? "explicit" : "starved";
      stream_policy_.note(moving, now, /*allow_switch=*/false);
      stream_policy_.exiting = false;
      if (!stream_policy_.streaming) {
        // Even an explicit hold must respect the cooldown after a rollback;
        // otherwise the next frame repeats force -> rollback forever.
        mode_changed = try_force_stream();
      }
    } else {
      mode_changed = stream_policy_.note(moving, now, allow_switch);
    }
  }
  // Every accepted switch starts a new epoch with a keyframe: the stream path
  // forces an IDR/Keyframe on its first frame (never waits for a GOP), and the
  // tile path sends a full-screen keyframe so the old stream picture cannot
  // show through.
  if (mode_changed && stream_policy_.streaming) {
    stream_keyframe_pending_.store(true);
  } else if (mode_changed) {
    request_keyframe();
  }
  // Mirror the epoch for the session layer: it sends stream-epoch_id with the
  // first frame of the new mode so the decoder drops the old references.
  stream_epoch_.store(stream_policy_.epoch());
  if (mode_changed) {
    std::vector<diag_field> fields;
    fields.push_back({"mode", stream_policy_.streaming ? "stream" : "tiles"});
    fields.push_back({"trigger", switch_trigger});
    fields.push_back(
        {"moving_pct",
         std::to_string(static_cast<int>(stream_policy_.average() * 100.0))});
    fields.push_back({"epoch", std::to_string(stream_policy_.epoch())});
    fields.push_back({"dragging", dragging ? "1" : "0"});
    fields.push_back({"congested", congested ? "1" : "0"});
    diag().log(diag_level::info, "video.mode", std::string(), fields);
  }
  // A switch that cannot produce an encoder must leave the viewer on tiles
  // instead of parking the policy in "streaming" with no stream to send.
  const auto rollback_stream = [&](const char* reason) {
    if (!stream_policy_.streaming) return;
    stream_policy_.rollback(monotonic_ms());
    stream_epoch_.store(stream_policy_.epoch());
    stream_live_.store(false);
    // "仅使用视频流" must not retry force -> rollback every frame (or every
    // cooldown) when this host cannot build any stream encoder: one rollback
    // settles on tiles until the allowed codec set or host settings change.
    // The latch is only consulted by the stream-mode path; an explicit codec
    // selection or a settings change clears it.
    if (stream_fallback || stream_always) stream_force_latched_.store(true);
    const std::string host_caps = host_caps_text();
    std::fprintf(stderr,
                 "host: stream switch rollback (%s) epoch=%u budget=%dkbps "
                 "build_us=%llu fps=%d stream_mode=%d host_caps=%s\n",
                 reason, stream_policy_.epoch(), applied_budget_kbps_,
                 static_cast<unsigned long long>(build_time_us_.load()),
                 target_fps_.load(), stream_always ? 1 : 0, host_caps.c_str());
    diag().log(diag_level::warn, "video.mode", "stream switch rolled back",
               {{"reason", reason},
                {"epoch", std::to_string(stream_policy_.epoch())},
                {"stream_mode", stream_always ? "1" : "0"},
                {"host_caps", host_caps}});
  };
  // Mirror the mode for other threads: a session that joins now uses it to
  // wait for the stream keyframe instead of replaying a tile keyframe.
  // Claim a stream only once this frame actually gets an encoder below. The
  // movement policy engages with no codec the viewer set can decode (no GPU
  // encoder, or a client that advertises none), and the old mirror made every
  // new session wait for an AV1 keyframe that never came: the host kept
  // publishing tile frames the session could decode, yet it only ever saw
  // empty frames. A tile bootstrap is cheaper than a blank picture.
  stream_live_.store(false);
  // The frame published before any viewer connects is only a warm-up for the
  // welcome message's screen size. Building a stream encoder for it left a
  // full encoder object allocated on an idle host (`video.encoder ... built`
  // in the diag log with no viewer), and the frame goes out as tiles anyway
  // because the policy is not streaming. The first frame after a viewer joins
  // builds it then. A forced capture or the secure desktop is the one path
  // that may need the stream without an attached viewer.
  if (!active_.load() && !forced && !secure_desktop) {
    return nullptr;
  }
  // MOLINK_STREAM_LOG=1: one line per mode change, with the movement that
  // caused it. Without this a session that stays on tiles looks identical to
  // one the policy never armed.
  if (mode_changed && std::getenv("MOLINK_STREAM_LOG") != nullptr) {
    static thread_local uint64_t log_origin = 0;
    if (log_origin == 0) log_origin = now;
    // Say why the mode moved. A tile switch is the interesting case: it means
    // the user-visible path changed even though the content may look active.
    const char* reason = "movement_above_enter";
    if (!stream_policy_.streaming) {
      reason = "movement_below_exit";
    } else if (locked) {
      reason = "explicit_codec_lock";
    } else if (forced) {
      reason = "forced_stream";
    } else if (secure_desktop) {
      reason = "secure_desktop";
    } else if (explicit_stream) {
      reason = "explicit_stream";
    } else if (rate_starved_.load()) {
      reason = "starved_tile_path";
    }
    std::fprintf(stderr,
                 "host: stream %s t=+%llums epoch=%u reason=%s avg=%.1f%% "
                 "enter=%.1f%% exit=%.1f%% dragging=%d congested=%d "
                 "encoder_blocked=%d locked=%d in_cooldown=%d "
                 "budget=%dkbps build_us=%llu fps=%d "
                 "viewers av1=%d h264=%d vp9=%d vp8=%d\n",
                 stream_policy_.streaming ? "on" : "off",
                 static_cast<unsigned long long>(now - log_origin),
                 stream_policy_.epoch(), reason,
                 stream_policy_.average() * 100.0,
                 stream_policy_.enter_fraction * 100.0,
                 stream_policy_.exit_fraction * 100.0, dragging ? 1 : 0,
                 congested ? 1 : 0, encoder_blocked ? 1 : 0, locked ? 1 : 0,
                 cooldown_before ? 1 : 0, applied_budget_kbps_,
                 static_cast<unsigned long long>(build_time_us_.load()),
                 target_fps_.load(),
                 av1_stream_allowed_.load() ? 1 : 0,
                 h264_stream_allowed_.load() ? 1 : 0,
                 vp9_stream_allowed_.load() ? 1 : 0,
                 vp8_stream_allowed_.load() ? 1 : 0);
  }
  // Walk the ladder the viewers can decode, best first, and take the first
  // codec this host can actually encode: AV1 stream, then H.264 stream. A
  // viewer set that can decode neither keeps the capture on tiles.
  // Stream bitrate budget from the quality preset, shared by every codec:
  // bit/s = pixels x (bpp/1000) x fps. The top presets return 0, which means
  // constant quality with no ceiling.
  const quality_profile budget_profile =
      quality_profile_for(effective_quality());
  int budget_kbps = 0;
  // An explicit toolbar bitrate wins over the preset's bits-per-pixel budget.
  const int explicit_kbps = stream_bitrate_kbps_.load();
  if (explicit_kbps > 0) {
    budget_kbps = explicit_kbps;
  } else if (budget_profile.stream_bits_per_pixel_x1000 > 0) {
    const double pixels = static_cast<double>(screen_w) * screen_h;
    const int fps = (std::max)(1, target_fps_.load());
    budget_kbps = static_cast<int>(pixels *
                                  budget_profile.stream_bits_per_pixel_x1000 *
                                  fps / 1000000.0);
    budget_kbps = std::clamp(budget_kbps, 400, 60000);
  }
  // The QoS weights scale whatever the user or the preset asked for; they
  // never replace the anchor itself, so the budget springs back when the link
  // recovers.
  if (budget_kbps > 0) {
    budget_kbps = std::clamp(
        static_cast<int>(budget_kbps * qos_scale_.load()), 200, 60000);
  }
  const std::vector<video_codec> allowed_ladder = video_ladder(
      av1_stream_allowed_.load(), h264_stream_allowed_.load(),
      /*av1_patches_ok=*/false, vp9_stream_allowed_.load(),
      vp8_stream_allowed_.load());
  std::vector<video_codec> host_ladder;
  if (allowed_ladder.empty() && (stream_fallback || stream_always)) {
    // No viewer plan yet (or the viewer declared no codec at all): the host's
    // own stream backends still have to produce a picture in "仅使用视频流"
    // instead of rolling back to tiles. Once the supervisor's plan arrives
    // the allowed flags converge this ladder to what the viewer can decode.
    host_ladder = host_fallback_ladder();
  }
  const std::vector<video_codec> ladder =
      choose_stream_ladder(allowed_ladder, stream_fallback, stream_always,
                           host_ladder, forced || secure_desktop);
  if (ladder.empty()) {
    const bool stream_log = std::getenv("MOLINK_STREAM_LOG") != nullptr;
    if (stream_log) {
      static uint64_t last_ladder_log_ms = 0;
      const uint64_t log_now = monotonic_ms();
      if (last_ladder_log_ms == 0 ||
          log_now >= last_ladder_log_ms + 1000) {
        last_ladder_log_ms = log_now;
        const std::string host_caps = host_caps_text();
        std::fprintf(stderr,
                     "host: ladder empty stream_always=%d fallback=%d "
                     "host_caps=%s\n",
                     stream_always ? 1 : 0, stream_fallback ? 1 : 0,
                     host_caps.c_str());
      }
    }
    // The legacy line means "the viewer set conflicts with this host's
    // codecs"; in stream mode that is no longer a tiles decision, so it is
    // only reported for the adaptive tile fallback path.
    if (!stream_always && !stream_fallback &&
        std::getenv("MOLINK_STREAM_LOG") != nullptr) {
      static bool logged = false;
      if (!logged) {
        logged = true;
        std::fprintf(stderr, "host: no stream codec every viewer can decode\n");
      }
    }
    rollback_stream("no decodable codec");
    return nullptr;
  }
  // Rungs below the primary stay available for viewers that cannot decode it:
  // the secondary encoder is built on demand and kept, so joining with another
  // codec never rebuilds the primary.
  // Read the secondary's codec before the ladder below overwrites it: after
  // this point `secondary_codec_` names the rung the ladder *wants* second,
  // not the one the live secondary encoder actually produces.
  const bool secondary_encodes_front =
      stream_encoder_secondary_ != nullptr &&
      stream_encoder_ != nullptr &&
      ladder.front() == secondary_codec_;
  ladder_ = ladder;
  if (ladder.size() > 1) {
    secondary_codec_ = ladder[1];
    secondary_available_ = true;
  } else {
    secondary_available_ = false;
  }
  const bool codec_changed = stream_encoder_ && video_codec_ != ladder.front();
  const bool budget_changed = applied_budget_kbps_ != budget_kbps;
  // Make before break: building a new encoder can take a second on the CPU
  // VP9/VP8 path. Keep the old one producing frames meanwhile, so the viewer's
  // picture never stops updating; the swap happens next frame.
  const auto build_next_encoder = [&](const char* reason) {
    av1_encoding_settings settings;
    {
      std::lock_guard<std::mutex> lock(av1_settings_mutex_);
      settings = av1_settings_;
    }
    av1_encoder_config config;
    config.device = settings.device;
    config.speed = settings.speed;
    config.threads = settings.threads;
    config.max_bitrate_kbps = budget_kbps;
    config.rate_mode = effective_rate_mode(budget_kbps);
    for (const video_codec codec : ladder) {
      std::string error;
      if (auto encoder = make_stream_encoder(config, codec, &error)) {
        stream_encoder_next_ = std::move(encoder);
        next_codec_ = codec;
        next_budget_kbps_ = budget_kbps;
        break;
      }
    }
    if (stream_encoder_next_ != nullptr) {
      switch_pending_ = true;
      diag().log(diag_level::info, "video.encoder", std::string(),
                 {{"action", "rebuild"},
                  {"reason", reason},
                  {"codec", video_codec_name(ladder.front())},
                  {"kbps", std::to_string(budget_kbps)},
                  {"backend", backend()}});
    } else {
      // The new rung cannot be built: keep the old picture instead of
      // dropping to tiles, and let the next evaluation try again.
      stream_keyframe_pending_.store(false);
    }
  };
  if (stream_encoder_ && (codec_changed || budget_changed)) {
    const bool pending_matches =
        switch_pending_ && next_codec_ == ladder.front() &&
        next_budget_kbps_ == budget_kbps;
    // A front rung the live secondary already encodes means the viewer that
    // needed the primary went away. Promote the secondary instead of building
    // a new primary: the encoder and its reference chain stay, so the viewer
    // left behind never sees a keyframe or a stalled picture, and the epoch
    // (the tile/stream switch id) does not move because the mode did not.
    const stream_switch_action switch_action = plan_stream_switch(
        ladder.front(), video_codec_, secondary_encodes_front,
        secondary_codec_);
    if (switch_action == stream_switch_action::promote_secondary &&
        (!budget_changed ||
         stream_encoder_secondary_->set_bitrate(
             static_cast<uint32_t>(budget_kbps)))) {
      stream_encoder_ = std::move(stream_encoder_secondary_);
      set_video_codec(ladder.front());
      applied_budget_kbps_ = budget_kbps;
      // A replacement built for the old front is irrelevant now, and its
      // pending swap must not fire later.
      stream_encoder_next_.reset();
      switch_pending_ = false;
      // The promoted chain continues; a keyframe is owed only when the
      // secondary had not produced a frame yet (it was built but nobody has
      // decoded from it), in which case its first encode is its keyframe.
      stream_keyframe_pending_.store(secondary_keyframe_pending_.exchange(false));
      diag().log(diag_level::info, "video.encoder", "promoted",
                 {{"codec", video_codec_name(video_codec_)},
                  {"kbps", std::to_string(applied_budget_kbps_)},
                  {"backend", backend()}});
    } else if (pending_matches) {
      // The new encoder exists and its first encode is a keyframe: take over
      // now and let the old bitstream go.
      stream_encoder_ = std::move(stream_encoder_next_);
      set_video_codec(next_codec_);
      applied_budget_kbps_ = next_budget_kbps_;
      switch_pending_ = false;
      stream_keyframe_pending_.store(true);
      diag().log(diag_level::info, "video.encoder", "switched",
                 {{"codec", video_codec_name(video_codec_)},
                  {"kbps", std::to_string(applied_budget_kbps_)},
                  {"backend", backend()}});
    } else if (!codec_changed && !switch_pending_ &&
               stream_encoder_->set_bitrate(
                   static_cast<uint32_t>(budget_kbps))) {
      // The QoS controller moved the budget: apply it to the live encoder so
      // its reference chain (and the viewer's decoder state) survives. Before
      // this, every one-second weight change re-created the encoder and
      // inserted a full keyframe, which is exactly the stutter the controller
      // is trying to avoid.
      applied_budget_kbps_ = budget_kbps;
      diag().log(diag_level::info, "video.encoder", "bitrate",
                 {{"codec", video_codec_name(video_codec_)},
                  {"kbps", std::to_string(applied_budget_kbps_)},
                  {"backend", backend()}});
    } else {
      // Codec change, or a backend without an in-place rate control: rebuild
      // on the side and swap next frame. The log names the reason so a field
      // report can tell a codec switch from a rate-control fallback.
      build_next_encoder(codec_changed ? "codec" : "budget");
    }
  }
  if (!stream_policy_.streaming && !stream_policy_.armed) return nullptr;
  // A host without any stream encoder (no GPU, no SVT) would otherwise retry
  // and log on every frame. Look again a few seconds later: the device can
  // show up late (driver ready, GPU freed), but not at frame rate.
  constexpr uint64_t kEncoderRetryMs = 5000;
  if (!stream_encoder_ && encoder_retry_at_ms_ != 0 &&
      monotonic_ms() < encoder_retry_at_ms_) {
    return nullptr;
  }
  if (!stream_encoder_) {
    // Created when the content approaches the threshold, so the switch itself
    // does not pay the encoder start-up.
    av1_encoding_settings settings;
    {
      std::lock_guard<std::mutex> lock(av1_settings_mutex_);
      settings = av1_settings_;
    }
    av1_encoder_config config;
    // The configured device, which defaults to "auto": that prefers the GPU
    // stream encoder and keeps SVT-AV1 behind it. A 1080p screen at the CPU's
    // few hundred milliseconds per frame cannot sustain the moving-picture
    // path the stream exists for, so the host settings still let an operator
    // pin "cpu-svt" when the GPU is reserved for something else.
    config.device = settings.device;
    config.speed = settings.speed;
    config.threads = settings.threads;
    config.max_bitrate_kbps = budget_kbps;
    config.rate_mode = effective_rate_mode(budget_kbps);
    video_codec chosen = ladder.front();
    for (const video_codec codec : ladder) {
      std::string error;
      if (auto encoder = make_stream_encoder(config, codec, &error)) {
        stream_encoder_ = std::move(encoder);
        chosen = codec;
        break;
      }
      std::fprintf(stderr, "molink: %s\n", error.c_str());
    }
    // Remember a failed attempt so the next frames skip the retry (and the
    // log line). A success clears it.
    encoder_retry_at_ms_ = stream_encoder_ ? 0 : monotonic_ms() + kEncoderRetryMs;
    set_video_codec(chosen);
    applied_budget_kbps_ = stream_encoder_ ? budget_kbps : -1;
    if (stream_encoder_) {
      stream_keyframe_pending_.store(true);
      diag().log(diag_level::info, "video.encoder", "built",
                 {{"codec", video_codec_name(video_codec_)},
                  {"kbps", std::to_string(applied_budget_kbps_)},
                  {"backend", backend()}});
    } else {
      diag().log(diag_level::warn, "video.encoder", "no encoder could be built",
                 {{"backend", backend()}});
      // No rung could be built: stay on tiles and roll the policy back, so a
      // session does not wait for a stream keyframe that will never come.
      rollback_stream("no encoder");
      return nullptr;
    }
  }
  if (std::getenv("MOLINK_STREAM_LOG") != nullptr) {
    static thread_local uint64_t last_mode_log = 0;
    const uint64_t now = monotonic_ms();
    if (now - last_mode_log >= 1000) {
      last_mode_log = now;
      const capture_pacing_stats pacing = pacing_.snapshot(pipeline_now_us());
      std::fprintf(stderr,
                   "host: capture mode streaming=%d epoch=%u avg=%.1f%% "
                   "dragging=%d congested=%d blocked=%d secure=%d ladder=%zu "
                   "encoder=%d backend=%s kf_requests=%llu kf_starts=%llu "
                   "depth=%d queue=%d picked_age_ms=%llu encode_ms=%llu "
                   "sampled_fps=%.1f encoded_fps=%.1f\n",
                   stream_policy_.streaming ? 1 : 0, stream_policy_.epoch(),
                   stream_policy_.average() * 100.0, dragging ? 1 : 0,
                   congested ? 1 : 0, encoder_blocked ? 1 : 0,
                   secure_desktop ? 1 : 0, ladder.size(),
                   stream_encoder_ ? 1 : 0, backend().c_str(),
                   static_cast<unsigned long long>(
                       stream_keyframe_requests_.load()),
                   static_cast<unsigned long long>(
                       stream_keyframe_starts_.load()),
                   pacing.depth, pacing.queue_size,
                   static_cast<unsigned long long>(pacing.picked_age_us / 1000),
                   static_cast<unsigned long long>(pacing.encode_us / 1000),
                   pacing.sampled_fps, pacing.encoded_fps);
    }
  }
  if (!stream_policy_.streaming || !stream_encoder_) return nullptr;
  // This frame really is going to the stream encoder, so a joining session
  // may wait for its keyframe; see the store(false) above.
  stream_live_.store(true);
  keyframe = stream_keyframe_pending_.load();
  stream_keyframe_pending_.store(false);
  if (keyframe) stream_keyframe_starts_.fetch_add(1, std::memory_order_relaxed);
  return stream_encoder_.get();
}

av1_stream_encoder* capture_base::secondary_stream_encoder(bool& keyframe) {
  keyframe = false;
  if (!secondary_available_ || video_codec_ == secondary_codec_) return nullptr;
  if (stream_encoder_secondary_ == nullptr) {
    av1_encoding_settings settings;
    {
      std::lock_guard<std::mutex> lock(av1_settings_mutex_);
      settings = av1_settings_;
    }
    av1_encoder_config config;
    config.device = settings.device;
    config.speed = settings.speed;
    config.threads = settings.threads;
    const int kbps = applied_budget_kbps_ > 0 ? applied_budget_kbps_ : 4000;
    config.max_bitrate_kbps = kbps;
    config.rate_mode = effective_rate_mode(kbps);
    // Walk every rung below the primary. A codec this build cannot encode
    // (e.g. no H.264 backend) is skipped once and remembered, so the next
    // rung still serves a viewer the primary cannot.
    for (std::size_t i = 1; i < ladder_.size(); ++i) {
      const video_codec codec = ladder_[i];
      if (codec == video_codec_ || secondary_failed_.count(codec) != 0) {
        continue;
      }
      std::string error;
      if (auto encoder = make_stream_encoder(config, codec, &error)) {
        stream_encoder_secondary_ = std::move(encoder);
        secondary_codec_ = codec;
        secondary_keyframe_pending_.store(true);
        diag().log(diag_level::info, "video.encoder", "built secondary",
                   {{"codec", video_codec_name(codec)},
                    {"kbps", std::to_string(kbps)}});
        break;
      }
      secondary_failed_.insert(codec);
      std::fprintf(stderr, "molink: secondary encoder %s: %s\n",
                   video_codec_name(codec), error.c_str());
    }
    if (!stream_encoder_secondary_) {
      secondary_available_ = false;
      return nullptr;
    }
  }
  keyframe = secondary_keyframe_pending_.exchange(false);
  return stream_encoder_secondary_.get();
}

bool capture_base::tile_seq(std::vector<uint8_t>& out) {
  std::lock_guard<std::mutex> lock(mutex_);
  if (clock_cols_ == 0 || clock_rows_ == 0 || cell_seq_.empty()) return false;
  out.resize(8 + cell_seq_.size() * 4);
  auto put16 = [&out](std::size_t at, uint16_t value) {
    out[at] = static_cast<uint8_t>(value & 0xff);
    out[at + 1] = static_cast<uint8_t>(value >> 8);
  };
  put16(0, clock_cols_);
  put16(2, clock_rows_);
  put16(4, 128);
  put16(6, 0);
  for (std::size_t i = 0; i < cell_seq_.size(); ++i) {
    const uint32_t value = cell_seq_[i];
    for (int byte = 0; byte < 4; ++byte) {
      out[8 + i * 4 + byte] = static_cast<uint8_t>(value >> (8 * byte));
    }
  }
  return true;
}

void capture_base::request_tiles(const std::vector<tile_rect>& rects) {
  if (rects.empty()) return;
  bool added = false;
  {
    std::lock_guard<std::mutex> lock(tile_refresh_mutex_);
    for (const tile_rect& rect : rects) {
      if (rect.w <= 0 || rect.h <= 0) continue;
      tile_dirty_rect dirty;
      dirty.x = rect.x;
      dirty.y = rect.y;
      dirty.width = rect.w;
      dirty.height = rect.h;
      dirty.valid = true;
      tile_refresh_rects_.push_back(dirty);
      added = true;
    }
  }
  if (!added) return;
  tile_refresh_pending_.store(true);
  // A static desktop sleeps between grabs; wake it so the dirty blocks ride
  // the next normal frame instead of waiting for a screen change.
  notify_wake();
}

bool capture_base::tile_refresh_pending() const {
  return tile_refresh_pending_.load();
}

std::vector<tile_dirty_rect> capture_base::take_tile_refresh(
    std::size_t* served_cells) {
  std::vector<tile_dirty_rect> rects;
  {
    std::lock_guard<std::mutex> lock(tile_refresh_mutex_);
    rects.swap(tile_refresh_rects_);
    tile_refresh_pending_.store(false);
  }
  if (rects.empty()) return rects;
  if (served_cells != nullptr) {
    uint16_t cols = 0;
    uint16_t rows = 0;
    {
      std::lock_guard<std::mutex> lock(mutex_);
      cols = clock_cols_;
      rows = clock_rows_;
    }
    std::uint64_t cells = 0;
    if (cols > 0 && rows > 0) {
      std::vector<uint8_t> seen(static_cast<std::size_t>(cols) * rows, 0);
      for (const tile_dirty_rect& rect : rects) {
        const int c0 = std::max(0, rect.x / 128);
        const int c1 = std::min<int>(cols - 1, (rect.x + rect.width - 1) / 128);
        const int r0 = std::max(0, rect.y / 128);
        const int r1 =
            std::min<int>(rows - 1, (rect.y + rect.height - 1) / 128);
        for (int row = r0; row <= r1; ++row) {
          for (int col = c0; col <= c1; ++col) {
            const std::size_t at = static_cast<std::size_t>(row) * cols + col;
            if (seen[at] == 0) {
              seen[at] = 1;
              ++cells;
            }
          }
        }
      }
    } else {
      for (const tile_dirty_rect& rect : rects) {
        cells += static_cast<std::uint64_t>(
            (rect.width + 127) / 128) * ((rect.height + 127) / 128);
      }
    }
    *served_cells = static_cast<std::size_t>(cells);
    tile_refresh_served_cells_.fetch_add(cells);
  }
  return rects;
}

void capture_base::touch_cell_clock(const std::vector<std::pair<int, int>>& cells,
                                    uint64_t ts_us, uint32_t seq) {
  if (cells.empty()) return;
  std::lock_guard<std::mutex> lock(mutex_);
  if (clock_cols_ == 0 || clock_rows_ == 0 || cell_clock_.empty()) return;
  for (const auto& cell : cells) {
    if (cell.first < 0 || cell.second < 0 || cell.first >= clock_cols_ ||
        cell.second >= clock_rows_) {
      continue;
    }
    const std::size_t at =
        static_cast<std::size_t>(cell.second) * clock_cols_ + cell.first;
    cell_clock_[at] = ts_us;
    cell_seq_[at] = seq;
  }
}

void capture_base::note_tile_send(uint64_t bytes, uint64_t send_us) {
  if (bytes == 0) return;
  const double seconds = send_us == 0 ? 1e-6
                                      : static_cast<double>(send_us) / 1e6;
  double bps = static_cast<double>(bytes) / seconds;
  bps = std::clamp(bps, 64.0 * 1024.0, 2.0 * 1024.0 * 1024.0 * 1024.0);
  std::lock_guard<std::mutex> lock(tile_refresh_mutex_);
  tile_send_bps_ = tile_send_bps_ * 0.8 + bps * 0.2;
}

void capture_base::note_tile_pack_metrics(const captured_frame& frame) {
  if (frame.av1_only || frame.payload.empty()) return;
  protocol::parsed_frame parsed;
  std::string error;
  if (!protocol::parse_frame_payload(frame.payload.data(),
                                     frame.payload.size(), parsed, error)) {
    return;
  }
  if (parsed.tiles.empty()) return;
  const uint16_t width = parsed.header.screen_w;
  const uint16_t height = parsed.header.screen_h;
  if (width == 0 || height == 0) return;
  const int cols = (width + 127) / 128;
  const int rows = (height + 127) / 128;
  std::vector<uint8_t> seen(static_cast<std::size_t>(cols) * rows, 0);
  std::size_t cells = 0;
  for (const protocol::tile_view& tile : parsed.tiles) {
    if (tile.w == 0 || tile.h == 0) continue;
    const int c0 = tile.x / 128;
    const int c1 = std::min<int>(cols - 1, (tile.x + tile.w - 1) / 128);
    const int r0 = tile.y / 128;
    const int r1 = std::min<int>(rows - 1, (tile.y + tile.h - 1) / 128);
    for (int row = r0; row <= r1; ++row) {
      for (int col = c0; col <= c1; ++col) {
        const std::size_t at = static_cast<std::size_t>(row) * cols + col;
        if (seen[at] == 0) {
          seen[at] = 1;
          ++cells;
        }
      }
    }
  }
  const std::size_t blobs = parsed.tiles.size();
  const double covered_pixels =
      static_cast<double>(cells) * 128.0 * 128.0;
  const double area_pct =
      100.0 * covered_pixels / (static_cast<double>(width) * height);
  uint64_t build_us = frame.encode_end_us > frame.encode_start_us
                          ? frame.encode_end_us - frame.encode_start_us
                          : 0;
  const uint64_t forced_us = tile_pack_forced_build_us_.exchange(0);
  build_us += forced_us;
  const uint64_t bytes = frame.payload.size();
  double bps = 4.0 * 1024.0 * 1024.0;
  {
    std::lock_guard<std::mutex> lock(tile_refresh_mutex_);
    bps = tile_send_bps_;
  }
  const uint64_t send_us =
      static_cast<uint64_t>(static_cast<double>(bytes) * 1e6 / bps);
  const double raw_us =
      covered_pixels * 4.0 * 1e6 / std::max(1.0, bps);
  const double instant_ratio =
      raw_us > 0.0 ? static_cast<double>(build_us + send_us) / raw_us : 0.0;
  if (tile_pack_ratio_ema_ <= 0.0) {
    tile_pack_ratio_ema_ = instant_ratio;
  } else {
    tile_pack_ratio_ema_ =
        tile_pack_ratio_ema_ * 0.75 + instant_ratio * 0.25;
  }
  const double ratio = tile_pack_ratio_ema_;
  const uint64_t now_ms = static_cast<uint64_t>(
      std::chrono::duration_cast<std::chrono::milliseconds>(
          std::chrono::steady_clock::now().time_since_epoch())
          .count());
  const char* strategy_names[] = {"cells", "rects", "full"};
  tile_pack_strategy strategy = tile_pack_mode();
  bool switched = false;
  if (tile_pack_baseline_ <= 0.0) {
    tile_pack_baseline_ = ratio;
  } else if (strategy == tile_pack_strategy::full) {
    if (ratio < tile_pack_baseline_) {
      ++tile_pack_low_streak_;
      tile_pack_high_streak_ = 0;
    } else {
      tile_pack_low_streak_ = 0;
    }
    if (tile_pack_low_streak_ >= 10) {
      tile_pack_mode_.store(static_cast<uint8_t>(tile_pack_strategy::rects));
      tile_pack_baseline_ = ratio;
      tile_pack_low_streak_ = 0;
      tile_pack_high_streak_ = 0;
      tile_pack_reason_ = "ratio_recovered";
      ++tile_pack_switches_;
      switched = true;
      strategy = tile_pack_strategy::rects;
    }
  } else {
    if (ratio > tile_pack_baseline_ * 1.25) {
      ++tile_pack_high_streak_;
      tile_pack_low_streak_ = 0;
    } else if (ratio < tile_pack_baseline_) {
      ++tile_pack_low_streak_;
      tile_pack_high_streak_ = 0;
      if (strategy == tile_pack_strategy::rects && tile_pack_low_streak_ >= 10) {
        tile_pack_mode_.store(static_cast<uint8_t>(tile_pack_strategy::cells));
        tile_pack_reason_ = "ratio_recovered";
        ++tile_pack_switches_;
        tile_pack_low_streak_ = 0;
        switched = true;
        strategy = tile_pack_strategy::cells;
      }
    } else {
      tile_pack_high_streak_ = 0;
      tile_pack_low_streak_ = 0;
    }
    if (tile_pack_high_streak_ >= 3) {
      if (strategy == tile_pack_strategy::cells) {
        tile_pack_mode_.store(static_cast<uint8_t>(tile_pack_strategy::rects));
        strategy = tile_pack_strategy::rects;
      } else if (strategy == tile_pack_strategy::rects) {
        tile_pack_mode_.store(static_cast<uint8_t>(tile_pack_strategy::full));
        strategy = tile_pack_strategy::full;
      }
      tile_pack_reason_ = "cost_ratio_high";
      ++tile_pack_switches_;
      tile_pack_high_streak_ = 0;
      tile_pack_low_streak_ = 0;
      switched = true;
    }
    if (strategy != tile_pack_strategy::full) {
      tile_pack_baseline_ = tile_pack_baseline_ * 0.92 + ratio * 0.08;
    }
  }
  if (std::getenv("MOLINK_STREAM_LOG") != nullptr &&
      (switched || now_ms >= tile_pack_last_log_ms_ + 1000)) {
    tile_pack_last_log_ms_ = now_ms;
    std::fprintf(stderr,
                 "host: tile pack strategy=%s blobs=%zu cells=%zu "
                 "area_pct=%.1f build_us=%llu bytes=%zu send_us=%llu "
                 "ratio=%.4f switches=%u reason=%s\n",
                 strategy_names[static_cast<int>(strategy)], blobs, cells,
                 area_pct, static_cast<unsigned long long>(build_us), bytes,
                 static_cast<unsigned long long>(send_us), ratio,
                 tile_pack_switches_, tile_pack_reason_.c_str());
  }
}

void capture_base::note_build_time(uint64_t us) {
  // A preset change asks the capture thread to forget the previous preset's
  // measurements; the API thread only sets the flag.
  if (av1_budget_reset_.exchange(false)) {
    av1_budget_.reset();
    av1_qp_offset_.store(0);
  }
  // An exponential average keeps one slow keyframe from pinning the value.
  const uint64_t previous = build_time_us_.load();
  const uint64_t average = previous == 0 ? us : (previous * 7 + us) / 8;
  build_time_us_.store(average);

  // A host that cannot encode one frame inside the budget the viewer asked
  // for settles at a handful of frames per second: every frame is sharp, but
  // the picture visibly stutters. Raise the AV1 QP a step at a time until the
  // encoder fits the budget again (see quality_av1_qp()).
  const uint64_t budget_us = frame_budget_us(target_fps_.load());
  const int offset =
      adapt_av1_qp_offset(av1_qp_offset_.load(), average, budget_us);
  av1_qp_offset_.store(offset);

  // Quality cannot be traded away forever: once the QP is at its bound the
  // preset first halves the large rectangles (a quarter of the encode work,
  // and the step that keeps a video moving without the tile path's bytes), and
  // only when that is not enough does it hand the picture to the tiles.
  if (!av1_allowed_.load() ||
      !quality_profile_for(effective_quality()).av1_fallback_to_tiles) {
    return;
  }
  // A viewer that reports dropped frames, or a painted rate far below the
  // request, cannot consume full detail even when the encoder is fast. Halve
  // the large rectangles on both paths while it lasts: the tile path has no
  // other lever on bytes per frame.
  const bool pressure = viewer_pressure_.load();
  tile_downscale_.store(pressure);
  if (pressure && !av1_downscale_.load()) av1_downscale_.store(true);

  const bool over_budget = average > budget_us;
  if (over_budget && offset >= kMaxAv1QpOffset && !av1_downscale_.load()) {
    av1_downscale_.store(true);
    return;  // judge the halved frames on their own
  }
  if (!over_budget && !pressure && av1_downscale_.load() &&
      average * 5 < budget_us * 3) {
    av1_downscale_.store(false);  // comfortable again: restore sharpness
  }
  av1_budget_.note_frame(
      over_budget,
      offset >= kMaxAv1QpOffset && av1_downscale_.load(), monotonic_ms());
}

void capture_base::start_pacing_worker() {
  if (pacing_worker_running_.exchange(true)) return;
  pacing_.reset(target_fps());
  pacing_worker_ = std::thread([this] {
    while (pacing_worker_running_.load()) {
      capture_sample chosen;
      bool have_chosen = false;
      bool pick_forced = false;
      uint64_t pick_age_us = 0;
      int pick_queue = 0;
      {
        std::unique_lock<std::mutex> lock(sample_queue_mutex_);
        while (pacing_worker_running_.load() && sample_queue_.empty()) {
          sample_queue_cv_.wait_for(lock, std::chrono::milliseconds(20));
        }
        if (!pacing_worker_running_.load()) break;
        if (sample_queue_.empty()) continue;
        std::vector<uint64_t> seqs;
        std::vector<uint64_t> timestamps;
        seqs.reserve(sample_queue_.size());
        timestamps.reserve(sample_queue_.size());
        for (const capture_sample& queued : sample_queue_) {
          seqs.push_back(queued.seq);
          timestamps.push_back(queued.ts_us);
        }
        const pacing_pick pick = pacing_.pick(
            seqs, timestamps, last_picked_sample_seq_, pipeline_now_us());
        if (pick.status == pacing_pick_status::wait) {
          sample_queue_cv_.wait_for(lock, std::chrono::milliseconds(2));
          continue;
        }
        if (pick.status != pacing_pick_status::ready) {
          sample_queue_cv_.wait_for(lock, std::chrono::milliseconds(5));
          continue;
        }
        const int end = std::min<int>(pick.index,
                                      static_cast<int>(sample_queue_.size()) - 1);
        for (int i = 0; i <= end; ++i) {
          const std::size_t bytes = sample_queue_.front().pixels.size();
          if (i == end) chosen = std::move(sample_queue_.front());
          sample_queue_bytes_ -= bytes;
          sample_queue_.pop_front();
        }
        last_picked_sample_seq_ = static_cast<int64_t>(chosen.seq);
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
      const uint64_t start = pipeline_now_us();
      encode_sample(chosen);
      const uint64_t end = pipeline_now_us();
      pacing_.note_encode_done(end > start ? end - start : 0, end);
    }
  });
}

void capture_base::stop_pacing_worker() {
  if (!pacing_worker_running_.exchange(false)) return;
  {
    std::lock_guard<std::mutex> lock(sample_queue_mutex_);
    sample_queue_.clear();
    sample_queue_bytes_ = 0;
  }
  sample_queue_cv_.notify_all();
  if (pacing_worker_.joinable()) pacing_worker_.join();
}

void capture_base::submit_sample(capture_sample sample) {
  const uint64_t now_us = sample.ts_us != 0 ? sample.ts_us : pipeline_now_us();
  sample.ts_us = now_us;
  sample.seq = ++sample_seq_counter_;
  const std::size_t max_frames = static_cast<std::size_t>(
      std::clamp(pacing_target_fps() * 3, 8, 180));
  {
    std::lock_guard<std::mutex> lock(sample_queue_mutex_);
    sample_queue_bytes_ += sample.pixels.size();
    sample_queue_.push_back(std::move(sample));
    while (sample_queue_.size() > 1) {
      const capture_sample& front = sample_queue_.front();
      const bool too_old =
          front.ts_us < now_us && now_us - front.ts_us > kPacingMaxAgeUs;
      const bool too_many = sample_queue_.size() > max_frames;
      const bool too_big = sample_queue_bytes_ > kSampleQueueMaxBytes;
      if (!too_old && !too_many && !too_big) break;
      sample_queue_bytes_ -= front.pixels.size();
      sample_queue_.pop_front();
    }
  }
  pacing_.note_sample(now_us);
  sample_queue_cv_.notify_one();
}

void capture_base::publish(std::shared_ptr<captured_frame> frame) {
  stat_frames_.fetch_add(1);
  stat_bytes_.fetch_add(frame->payload.size());
  if (frame->keyframe) stat_keyframes_.fetch_add(1);
  // Stamp the mode epoch on the frame itself: the session layer compares it
  // with what the viewer last acknowledged and sends stream-epoch_id before
  // the first frame of a new mode.
  frame->stream_epoch = stream_epoch_.load();

  // The capture start is the anchor for "how long did the user's input wait".
  // Only the first event of a burst is kept (see note_input) and it is
  // consumed only by a frame that started after it; an input that arrives
  // while the grab is already running belongs to the next frame.
  const uint64_t input_us = pending_input_us_.load();
  if (input_us != 0 && frame->capture_start_us >= input_us) {
    uint64_t expected = input_us;
    if (pending_input_us_.compare_exchange_strong(expected, 0)) {
      const uint64_t delay = frame->capture_start_us - input_us;
      // A pending input that no frame answered for seconds is a real stall,
      // not noise; report it up to this bound, then treat it as history.
      if (delay <= 2000000ULL) frame->input_delay_us = delay;
    }
  }
  video_pipeline().note_capture(
      frame->trigger, frame->trigger_us, frame->capture_start_us,
      frame->capture_done_us, frame->encode_start_us, frame->encode_end_us,
      frame->input_delay_us);
  // Per-frame detail is opt-in (MOLINK_DIAG_LEVEL=debug). The info timeline
  // carries only the two-second summary.
  if (diag().would_log(diag_level::debug)) {
    diag().log(diag_level::debug, "video.frame", std::string(),
               {{"seq", std::to_string(frame->seq)},
                {"trigger", capture_trigger_name(frame->trigger)},
                {"capture_us",
                 std::to_string(frame->capture_done_us >
                                        frame->capture_start_us
                                    ? frame->capture_done_us -
                                          frame->capture_start_us
                                    : 0)},
                {"encode_us", std::to_string(frame->encode_end_us >
                                                     frame->encode_start_us
                                                 ? frame->encode_end_us -
                                                       frame->encode_start_us
                                                 : 0)},
                {"input_ms", std::to_string(frame->input_delay_us / 1000)},
                {"bytes", std::to_string(frame->payload.size() +
                                         frame->av1_payload.size())}});
  }

  note_tile_pack_metrics(*frame);
  const uint64_t refresh_cells =
      tile_refresh_served_cells_.exchange(0);
  if (refresh_cells > 0 &&
      std::getenv("MOLINK_AV1_LOG") != nullptr) {
    std::fprintf(stderr, "host: tile refresh cells=%zu bytes=%zu\n",
                 static_cast<std::size_t>(refresh_cells),
                 frame->payload.size());
  }
  std::lock_guard<std::mutex> lock(mutex_);
  update_cell_clock(*frame);
  latest_ = frame;
  history_bytes_ += frame->payload.size() + frame->av1_payload.size();
  history_.push_back(std::move(frame));
  const uint64_t newest_ts = history_.back()->ts_us;
  while (history_.size() > 1 &&
         (history_.size() > kHistoryMaxFrames ||
          history_bytes_ > kHistoryMaxBytes ||
          (newest_ts > history_.front()->ts_us &&
           newest_ts - history_.front()->ts_us > kHistoryMaxAgeUs))) {
    const auto& oldest = history_.front();
    history_bytes_ -=
        oldest->payload.size() + oldest->av1_payload.size();
    history_.pop_front();
  }
}

void capture_base::note_grab(bool full, uint16_t dirty_w, uint16_t dirty_h) {
  if (full) {
    stat_full_grabs_.fetch_add(1);
  } else {
    stat_rect_grabs_.fetch_add(1);
  }
  stat_dirty_w_.store(dirty_w);
  stat_dirty_h_.store(dirty_h);
}

void capture_base::note_grab_skip() {
  stat_grab_skips_.fetch_add(1);
}

void capture_base::note_tile_scan(uint32_t scanned, uint32_t total) {
  stat_tile_scan_.store(scanned);
  stat_tile_total_.store(total);
}

void capture_base::set_cursor(cursor_snapshot snapshot) {
  std::lock_guard<std::mutex> lock(cursor_mutex_);
  cursor_ = std::move(snapshot);
}

bool capture_base::cursor(cursor_snapshot& out) const {
  std::lock_guard<std::mutex> lock(cursor_mutex_);
  if (!cursor_.valid) return false;
  out = cursor_;
  return true;
}

bool capture_base::take_display_change(display_change_notice& out) {
  std::lock_guard<std::mutex> lock(display_notice_mutex_);
  if (!has_display_change_) return false;
  out = std::move(pending_display_change_);
  pending_display_change_ = display_change_notice{};
  has_display_change_ = false;
  return true;
}

void capture_base::note_display_change(display_change_notice notice) {
  std::lock_guard<std::mutex> lock(display_notice_mutex_);
  pending_display_change_ = std::move(notice);
  has_display_change_ = true;
}

uint32_t next_capture_seq() {
  return g_capture_seq.fetch_add(1, std::memory_order_relaxed) + 1;
}

uint32_t peek_capture_seq() {
  return g_capture_seq.load(std::memory_order_relaxed) + 1;
}

bool commit_capture_seq(uint32_t seq) {
  uint32_t expected = seq - 1;
  return g_capture_seq.compare_exchange_strong(expected, seq,
                                               std::memory_order_relaxed);
}

uint32_t publish_capture_seq(uint32_t peeked, std::vector<uint8_t>& payload,
                             std::vector<uint8_t>& av1_payload) {
  if (commit_capture_seq(peeked)) return peeked;
  const uint32_t fresh = next_capture_seq();
  const auto stamp = [fresh](std::vector<uint8_t>& bytes) {
    if (bytes.size() < 4) return;
    bytes[0] = static_cast<uint8_t>(fresh & 0xff);
    bytes[1] = static_cast<uint8_t>((fresh >> 8) & 0xff);
    bytes[2] = static_cast<uint8_t>((fresh >> 16) & 0xff);
    bytes[3] = static_cast<uint8_t>((fresh >> 24) & 0xff);
  };
  stamp(payload);
  stamp(av1_payload);
  return fresh;
}

capture_stats capture_base::stats() const {
  capture_stats s;
  s.frames = stat_frames_.load();
  s.keyframes = stat_keyframes_.load();
  s.full_grabs = stat_full_grabs_.load();
  s.rect_grabs = stat_rect_grabs_.load();
  s.grab_skips = stat_grab_skips_.load();
  s.bytes = stat_bytes_.load();
  s.last_dirty_w = stat_dirty_w_.load();
  s.last_dirty_h = stat_dirty_h_.load();
  s.last_tile_scan = stat_tile_scan_.load();
  s.last_tile_total = stat_tile_total_.load();
  s.last_damage_rects = stat_damage_rects_.load();
  s.last_damage_area = stat_damage_area_.load();
  return s;
}

void capture_base::note_damage(uint32_t rects, uint64_t union_area) {
  stat_damage_rects_.store(rects);
  stat_damage_area_.store(union_area);
}

std::shared_ptr<capture_source> start_capture(const capture_options& options,
                                              bool allow_display,
                                              std::string& note) {
  // The per-OS fallback order lives in the platform layer; this stays as the
  // capture-side entry point so callers and tests keep one name.
  return platform::make_capture(options, allow_display, note);
}

}  // namespace molink
