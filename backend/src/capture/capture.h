#pragma once

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <deque>
#include <memory>
#include <mutex>
#include <set>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "capture/av1_encoder.h"
#include "platform/display_awake.h"
#include "platform/display_layout.h"
#include "capture/frame_budget.h"
#include "capture/pacing_policy.h"
#include "capture/pipeline_stats.h"
#include "capture/stream_policy.h"
#include "capture/frame_encode.h"

namespace molink {

/// User-facing quality preset. The client resolves "auto" locally and sends
/// one of these three concrete modes; keeping auto out of the wire protocol
/// means a new heuristic does not need a core update.
enum class quality_mode : uint8_t {
  smooth,    ///< lossy 16-bit colour, fast zlib, higher frame rate
  balanced,  ///< lossless BGRA with the adaptive zlib policy
  quality,   ///< lossless BGRA, best zlib effort
  turbo,     ///< 8-bit grayscale, coarse changes, low frame rate
  raw,       ///< lossless BGRA without zlib (the client picks the frame rate)
  ultra,     ///< above quality: sharper initial QP, still real-time
  lossless,  ///< near-lossless stream, the top of the ladder
  automatic, ///< the host walks smooth..lossless from the viewer's frame rate
};

struct quality_profile {
  tile_format format = tile_format::bgra;
  compression_effort effort = compression_effort::balanced;
  /// False for the "lossless" preset: send original BGRA tiles untouched.
  bool compress = true;
  /// True when this preset wants bit-exact tiles. AV1 still runs for large
  /// rectangles on these presets, but at a near-lossless QP; small changes
  /// (text, UI) stay on the bit-exact tile path.
  bool lossless = true;
  /// AV1 quantizer for this preset: 1 is near-lossless, 63 the worst. SVT's
  /// minimum accepted QP is 1 in 4.x.
  int av1_qp = 24;
  /// Stream bitrate budget for this preset, in thousandths of a bit per pixel
  /// per frame. 0 means constant quality with no ceiling (the top presets).
  /// Every stream codec gets the same budget, so the codecs compete at equal
  /// bandwidth instead of one being capped and another unlimited.
  int stream_bits_per_pixel_x1000 = 45;
  /// The turbo preset is monochrome; AV1 must encode grayscale pixels.
  bool av1_grayscale = false;
  /// Upper bound on the AV1-encoded area per frame, as a percentage of the
  /// screen. Encoding a full 2520x1680 frame at a near-lossless QP cannot fit
  /// a capture frame budget, so the rest stays on the tile path. Ignored by
  /// full-frame mode, where every changed rectangle must be covered.
  int av1_max_area_percent = 100;
  /// Allow the capture to drop AV1 and fall back to zlib tiles when the
  /// encoder cannot keep up with the viewer's frame rate even at the coarsest
  /// QP (see av1_budget_policy). Tiles are lossless but several times larger on
  /// the wire, so presets that prioritise the smallest stream opt out.
  bool av1_fallback_to_tiles = true;
  /// Raise the configured change threshold to at least this value (0 = leave).
  int minimum_change_threshold = 0;
  /// Lower a non-zero change threshold to at most this value (0 = leave).
  int maximum_change_threshold = 0;
};

const char* quality_mode_name(quality_mode mode);
bool quality_mode_from_name(const std::string& name, quality_mode& out);
const char* tile_format_name(tile_format format);
bool tile_format_from_name(const std::string& name, tile_format& out);
quality_profile quality_profile_for(quality_mode mode);

/// One captured screen update, already encoded as a FRAME payload.
///
/// The payload is built on the capture thread so the event loop only has to
/// prepend a packet header. `keyframe` means every tile is present; otherwise
/// only tiles that changed since the previous frame are included.
/// Process-wide frame sequence. Every capture backend draws from the same
/// counter, so the sequence keeps increasing across a source swap (the secure
/// desktop and back). A per-source counter restarted at zero, and sessions
/// still remembered the old, higher number: the sender saw "nothing new" and
/// answered with empty frames until the new source counted past it.
uint32_t next_capture_seq();
/// The sequence number the next successful publish will use, without
/// consuming it. Capture backends call this before encoding and only
/// commit_capture_seq() when a frame is actually published, so a held stream
/// frame (no encoder output yet) does not leave a hole in the sequence.
uint32_t peek_capture_seq();
/// Consumes @p seq when it is still the next value. Returns false if another
/// source raced past it.
bool commit_capture_seq(uint32_t seq);
/// Commits @p peeked for a frame that is really being published. On the rare
/// race another source moved the counter, it claims a fresh number and rewrites
/// the frame-header sequence in @p payload and @p av1_payload; returns the
/// sequence the caller must stamp on the captured_frame.
uint32_t publish_capture_seq(uint32_t peeked, std::vector<uint8_t>& payload,
                             std::vector<uint8_t>& av1_payload);

/// One screen rectangle requested by a viewer's `request-tiles`. Coordinates
/// are screen pixels; the host aligns them to the 128 px clock grid.
struct tile_rect {
  int x = 0;
  int y = 0;
  int w = 0;
  int h = 0;
};

struct captured_frame {
  uint32_t seq = 0;
  /// Capture completion, epoch microseconds. Kept as the wire timestamp
  /// (protocol `ts_us`) and used by the replay history.
  uint64_t ts_us = 0;
  /// Pipeline timestamps, epoch microseconds. Backends that can measure them
  /// fill these in; the session and the `video.pipeline` summary consume them.
  /// `capture_start_us` is just before the grab, `capture_done_us` when the
  /// pixels are in hand and encoding begins.
  uint64_t capture_start_us = 0;
  uint64_t capture_done_us = 0;
  uint64_t encode_start_us = 0;
  uint64_t encode_end_us = 0;
  /// When the reason for this frame was observed (damage event, timer expiry,
  /// input arrival), and which reason it was.
  uint64_t trigger_us = 0;
  capture_trigger trigger = capture_trigger::timer;
  /// Capture start minus the last input event, when that input is recent
  /// (within a second). Diagnostic only; 0 means "no recent input".
  uint64_t input_delay_us = 0;
  bool keyframe = false;
  uint16_t width = 0;
  uint16_t height = 0;
  uint16_t tile_w = 0;
  uint16_t tile_h = 0;
  uint8_t codec = 0;  ///< protocol::codec of the payload
  std::vector<uint8_t> payload;
  /// stream_epoch_id: incremented on every tile <-> stream switch. The
  /// session layer forwards it to the client so it can drop the previous
  /// mode's references before waiting for the switch keyframe.
  uint32_t stream_epoch = 0;
  /// Optional AV1 picture (a complete FRAME payload with codec::av1). Covers
  /// every changed rectangle when full-frame AV1 is on, otherwise only the
  /// large ones that were removed from `payload`. Empty when AV1 is off or
  /// nothing qualified.
  std::vector<uint8_t> av1_payload;
  /// True when `av1_payload` is the whole picture and `payload` carries no
  /// tiles. The session then sends only the AV1 packet; sending both would
  /// waste the link on a duplicate image.
  bool av1_only = false;
  /// One entry per codec that was encoded from the same captured picture.
  /// `av1_payload` above is the **primary** stream (the field predates VP9 and
  /// H.264 primaries); each entry here is a lower rung for a viewer that
  /// cannot decode the primary. The session picks primary first, then the
  /// first variant the viewer can decode. Empty means "primary only".
  struct stream_variant {
    uint8_t codec = 0;  ///< protocol::codec of `payload`
    bool keyframe = false;
    std::vector<uint8_t> payload;
  };
  std::vector<stream_variant> variants;
};

/// One raw sampled picture travelling from a capture backend's sampler to its
/// encoder thread through the paced sample queue.
struct capture_sample {
  uint64_t seq = 0;  ///< sampler sequence assigned by submit_sample()
  uint64_t ts_us = 0;  ///< sampling completion, epoch microseconds
  uint64_t capture_start_us = 0;
  uint64_t capture_done_us = 0;
  uint64_t trigger_us = 0;
  capture_trigger trigger = capture_trigger::timer;
  uint16_t width = 0;
  uint16_t height = 0;
  uint16_t tile = 0;
  bool force_keyframe = false;
  /// Optional dirty rectangle (X11 partial reads, DXGI changed rect).
  bool has_damage = false;
  int damage_x = 0;
  int damage_y = 0;
  int damage_w = 0;
  int damage_h = 0;
  std::vector<uint8_t> pixels;
};

/// The pointer cursor as the display reports it. Cursor pixels are not part of
/// a screen grab on X11, so clients draw this separately.
struct cursor_snapshot {
  bool valid = false;
  uint32_t serial = 0;  ///< changes whenever the cursor shape changes
  uint16_t width = 0;
  uint16_t height = 0;
  uint16_t hotspot_x = 0;
  uint16_t hotspot_y = 0;
  int x = 0;  ///< pointer position in screen pixels
  int y = 0;
  std::vector<uint8_t> rgba;  ///< width * height * 4, non-premultiplied
};

/// A valid cursor snapshot with no shape: the viewer hides the remote cursor
/// (used when `show_remote_cursor` turns off mid-session).
inline cursor_snapshot hidden_cursor_snapshot() {
  cursor_snapshot snapshot;
  snapshot.valid = true;
  return snapshot;
}

/// One selectable monitor as reported by the capture backend. `width/height`
/// are capture pixels; `input_width/input_height` are the units the input
/// injector uses (points on macOS, desktop pixels on X11/Windows). `scale` is
/// capture pixels per input unit, derived with display_scale() so a scaled
/// desktop reports one number instead of two sizes.
struct display_info {
  int index = 0;
  std::string name;
  int x = 0;
  int y = 0;
  uint16_t width = 0;
  uint16_t height = 0;
  int input_width = 0;
  int input_height = 0;
  /// 1.0 unless frames and pointer coordinates use different grids (Wayland
  /// fractional scaling, macOS Retina).
  double scale = 1.0;
  bool primary = false;
};

/// One hotplug/resize/rotate change seen by a capture backend. The capture
/// thread records it; the session supervisor consumes it on its own clock and
/// broadcasts it to every viewer. Only the newest change is kept: a viewer
/// needs the current layout, not a history of intermediate states.
struct display_change_notice {
  display_change_reason reason = display_change_reason::none;
  /// Display being captured after the change (it may differ from the one
  /// captured before when the selected monitor disappeared).
  int index = 0;
  int width = 0;
  int height = 0;
  bool primary = false;
  /// Capture pixels per input unit of the display now captured.
  double scale = 1.0;
  /// The complete new monitor list, already re-indexed.
  std::vector<display_info> displays;
};

struct capture_stats {  uint64_t frames = 0;
  uint64_t keyframes = 0;
  uint64_t full_grabs = 0;
  uint64_t rect_grabs = 0;
  /// Slots the damage source let the loop rule out before reading anything.
  /// `full_grabs + rect_grabs + grab_skips` is the sampling rate the capture
  /// thread actually ran at, so a still desktop that keeps reading at the
  /// frame rate shows up as reads without skips instead of looking healthy.
  uint64_t grab_skips = 0;
  uint64_t bytes = 0;
  uint16_t last_dirty_w = 0;
  uint16_t last_dirty_h = 0;
  /// Tiles compared on the last published frame, against the tile count of
  /// the screen. A damage-limited frame only diffs the overlapping tiles, so
  /// the pair measures the diff scan a partial read actually paid for.
  uint32_t last_tile_scan = 0;
  uint32_t last_tile_total = 0;
  /// What the damage source reported for the last slot that had damage: how
  /// many rectangles it named, and the area of their union. X11's DAMAGE
  /// extension answers with one cumulative bounding box per event, so a
  /// scattered update shows up as rects=2 with the union covering the screen
  /// -- which is exactly why that slot reads the screen instead of a
  /// rectangle. A source that reports true regions would show the real count,
  /// and this is the field that says whether the split would pay off.
  uint32_t last_damage_rects = 0;
  uint64_t last_damage_area = 0;
};

struct capture_options {
  int fps = 15;
  uint16_t tile_size = 256;
  /// Compress tiles with zlib when the frame is compressible.
  bool compress = true;
  // Synthetic source dimensions (also the fallback when no display is
  // reachable). The X11 source uses the real screen size instead.
  uint16_t synthetic_width = 640;
  uint16_t synthetic_height = 360;
  /// Monitors the synthetic source publishes. More than one turns it into a
  /// stand-in for a multi-monitor host: every extra monitor is smaller than the
  /// previous one, so a switch is visible in the frame size alone and the
  /// display-selection path can be exercised without a display server.
  int synthetic_displays = 1;
  /// Per-channel delta that still counts as unchanged when diffing tiles.
  /// 0 = exact memcmp. A small value ignores anti-aliasing and encoder noise.
  int change_threshold = 4;
  /// Monitor index to capture initially (0 = first/primary).
  int display_index = 0;
  /// Include the host pointer in what the viewer paints. Off by default: the
  /// controller's own cursor is immediate, a captured cursor trails a frame.
  bool show_remote_cursor = false;
};

/// Host-level AV1 knobs from the settings page. `qp` and `max_area_percent`
/// are 0 when the active quality preset should decide.
struct av1_encoding_settings {
  std::string device = "auto";
  std::string speed = "auto";
  int qp = 0;
  int max_area_percent = 0;
  int threads = 0;
  /// AV1-only frames: every changed rectangle goes through the AV1 encoder and
  /// the tile payload is empty. Tiles are then only used when AV1 cannot run
  /// (no encoder, a viewer without a decoder, or an encode failure).
  bool full_frame = true;
};

/// The encoder config a host setting maps to. Shared by the capture's stream
/// encoder and the CPU speed measurement so both time the same preset.
inline av1_encoder_config av1_config_from_settings(
    const av1_encoding_settings& settings) {
  av1_encoder_config config;
  config.device = settings.device;
  config.speed = settings.speed;
  config.threads = settings.threads;
  return config;
}

/// Picks a tile edge from the detected CPU width: smaller tiles spread updates
/// more evenly and lower latency on strong machines; larger tiles reduce
/// per-tile overhead on weak ones.
uint16_t choose_tile_size();

class capture_source {
 public:
  virtual ~capture_source() = default;

  virtual bool start(std::string& err) = 0;
  virtual void stop() = 0;
  virtual bool running() const = 0;

  /// Short identifier: "x11-shm", "x11", "synthetic".
  virtual std::string backend() const = 0;

  /// How the loop learns that the screen changed: "xcb" when the server
  /// reports damaged rectangles, "timer-only" when it samples on the frame
  /// clock. Empty when the backend has no such split (DXGI hands over whole
  /// frames, the Wayland portal pushes them). Reported by /api/stats so a
  /// panel can say which path a host is on without reading the log.
  virtual std::string damage_mode() const { return std::string(); }

  /// True when the captured pixels already contain the host pointer (the
  /// Wayland portal composites it into the stream). The page then hides its
  /// own cursor instead of drawing a second one.
  virtual bool embedded_cursor() const { return false; }

  /// True when this capture reports the host pointer at all (embedded in the
  /// pixels or as a separate shape the page paints). Off by default.
  virtual bool remote_cursor() const { return false; }

  /// Live update of the `show_remote_cursor` setting. Backends that report the
  /// host pointer apply it on the next capture tick: off stops publishing and
  /// clears the viewer's cursor, on resumes. Default no-op for sources that do
  /// not report a cursor.
  virtual void set_show_remote_cursor(bool enabled) { (void)enabled; }

  /// Why a source that did start is degraded (for example the Wayland portal
  /// accepted the session only without a cursor mode). Empty when it runs as
  /// configured; platform_capture() copies it into capture_note.
  virtual std::string startup_note() const { return std::string(); }

  /// Tile format the active preset produces, for recovery paths that build
  /// tiles by hand (a refresh must not paint colour over a monochrome preset).
  virtual tile_format frame_format() const { return tile_format::bgra; }

  /// Most recent encoded frame, or nullptr before the first one.
  virtual std::shared_ptr<const captured_frame> latest() const = 0;

  /// Frame with exactly this capture sequence, or nullptr once it has been
  /// evicted from the history. Clients resuming after a stall replay from here
  /// instead of forcing a new keyframe.
  virtual std::shared_ptr<const captured_frame> find(uint32_t seq) const = 0;

  /// Ask the source to mark every tile in the next frame. Used when a client
  /// has no base image yet, or missed a frame.
  virtual void request_keyframe() = 0;

  /// Capture only while at least one client is watching. A static desktop with
  /// no viewers should not cost a core.
  virtual void set_active(bool active) = 0;

  /// Whether capture is currently expected to sample. Liveness reporting uses
  /// it to tell "the thread is asleep because nobody watches" from "the thread
  /// stopped while a viewer is waiting".
  ///
  /// Pure on purpose: a default (`false`) made a proxy that simply forgot to
  /// answer look like a sleeping host, and the only symptom was a Windows
  /// viewer being told its capture was `paused` while frames were arriving.
  /// Implementers are `capture_base` (the real sources) and `capture_switch`
  /// (the secure-desktop proxy), and the compiler now names both.
  virtual bool active() const = 0;

  /// Change the target capture rate (1..60). Used by the adaptive quality
  /// controller when a client reports high latency or low bandwidth. Sources
  /// that cannot pace themselves may ignore this.
  virtual void set_target_fps(int fps) { (void)fps; }

  /// The rate last requested by a client. 0 when the source does not pace.
  virtual int target_fps() const { return 0; }

  /// Smoothed time spent building and encoding one frame, in microseconds.
  /// Clients use it to tell a slow host encoder from a slow link; 0 when the
  /// source does not report it.
  virtual uint64_t build_time_us() const { return 0; }

  /// Select the encoding preset. Global to the host, like the capture rate:
  /// the next frame for every session uses it. Sources that build their own
  /// payloads (the synthetic pattern) may ignore this.
  virtual void set_quality(quality_mode mode) { (void)mode; }
  /// Toolbar sliders: explicit QP, bitrate ceiling, rate mode (0 automatic,
  /// 1 constant quality, 2 constant bitrate) and pixel format (0 gray8,
  /// 1 rgb565, 2 bgra, 3 rgb24; negative keeps the preset).
  virtual void set_stream_overrides(int qp, int bitrate_kbps, int rate_mode,
                                    int format) {
    (void)qp;
    (void)bitrate_kbps;
    (void)rate_mode;
    (void)format;
  }
  /// Weights the QoS controller applies on top of the user's anchors: a
  /// multiplicative bitrate scale, a small QP offset, and its verdict that a
  /// hard bitrate ceiling is needed now.
  virtual void set_stream_qos(double bitrate_scale, int qp_offset,
                              bool force_cbr) {
    (void)bitrate_scale;
    (void)qp_offset;
    (void)force_cbr;
  }
  virtual quality_mode quality() const { return quality_mode::balanced; }
  /// Current toolbar slider values; sources without sliders report the
  /// preset's own values through quality_format().
  virtual int stream_qp() const { return 0; }
  virtual int stream_bitrate_kbps() const { return 0; }
  virtual int stream_rate_mode_value() const { return 0; }
  virtual int stream_format_override() const { return -1; }
  virtual tile_format quality_format() const { return tile_format::bgra; }

  /// Whether the send thread may deflate a tile frame for a viewer that
  /// negotiated `tile-deflate`. `--no-compress` and the "raw" preset turn this
  /// off; the capture-side compressor obeys the same switch, so a host told
  /// not to compress never spends zlib CPU in either place.
  virtual bool tile_compress_allowed() const { return true; }

  /// Allow AV1 patches for the current session set. The session layer turns
  /// this on only when every watching session can decode AV1; the preset must
  /// also be a lossy one, since AV1 cannot preserve pixels bit-exactly.
  virtual void set_av1_allowed(bool allowed) { (void)allowed; }

  /// Host preference for the AV1 encoder (device, speed, QP and area caps).
  /// Applied on the capture thread with the next frame.
  virtual void set_av1_settings(const av1_encoding_settings& settings) {
    (void)settings;
  }

  /// Times one CPU AV1 full-screen encode with the host's AV1 settings at
  /// `width` x `height`. `measured == false` when this build has no software
  /// encoder. Blocking (a few frames), so callers keep the sample instead of
  /// asking again every tick.
  virtual av1_speed_sample measure_av1_speed(int width, int height) {
    (void)width;
    (void)height;
    return {};
  }

  /// Forced full-keyframe cadence in milliseconds. 0 disables it; backends may
  /// still run their built-in safety refresh. 1000 means one keyframe per
  /// second (the most real-time, at a large bandwidth cost).
  virtual void set_keyframe_interval_ms(int ms) { (void)ms; }

  /// Per-128px-cell capture timestamps of the newest pixels, as a binary
  /// tile-clock payload. False when the source has no grid yet.
  virtual bool tile_clock(std::vector<uint8_t>& out) {
    (void)out;
    return false;
  }

  /// Per-128px-cell capture sequence of the newest pixels, as a binary
  /// tile-sequence payload. Clients that advertised `seq_clock` use it to name
  /// the cells they missed exactly, without a timestamp window.
  virtual bool tile_seq(std::vector<uint8_t>& out) {
    (void)out;
    return false;
  }

  /// A viewer asked for these cells to be refreshed from the newest pixels.
  /// The host marks them as dirty blocks; the next normal tile frame carries
  /// them (there is deliberately no synchronous separate reply).
  virtual void request_tiles(const std::vector<tile_rect>& rects) {
    (void)rects;
  }

  /// Send-side timing for one tile frame, fed back for the adaptive pack
  /// strategy's cost rate. Default no-op for sources without the policy.
  virtual void note_tile_send(uint64_t bytes, uint64_t send_us) {
    (void)bytes;
    (void)send_us;
  }

  /// A viewer reported that it cannot keep up (dropped frames or a painted
  /// rate far below the request). The capture then sends less detail instead
  /// of waiting for the viewer's own frame-rate controller to give up.
  virtual void set_viewer_pressure(bool pressure) { (void)pressure; }

  /// One viewer-rate sample for the quality ladder (about once a second).
  /// `demand` is false when the host produced no frames in the window -- a
  /// static screen is not a stall and must not change the quality.
  virtual void note_viewer_rate(double fps, int target_fps, bool demand,
                                uint64_t now_ms) {
    (void)fps;
    (void)target_fps;
    (void)demand;
    (void)now_ms;
  }

  /// Whether the AV1 low-delay stream may be used. Only set while every live
  /// session can decode it.
  virtual void set_av1_stream_allowed(bool allowed) { (void)allowed; }
  /// Percentage of the screen that must move before the stream takes over.
  virtual void set_stream_enter_percent(int percent) { (void)percent; }
  /// A frame send was refused (transport queue full). The adaptive switch
  /// stands down for a short window instead of adding a keyframe on top of a
  /// backlog that is already draining.
  virtual void set_switch_inhibited(bool inhibited) { (void)inhibited; }
  /// Pointer activity for the adaptive switch: a pressed primary button (and
  /// the motion while it stays pressed) freezes tile <-> stream changes, so a
  /// drag never pays an encoder restart or a full-screen keyframe.
  virtual void note_pointer(bool button_down, bool moving,
                            uint64_t now_ms) {
    (void)button_down;
    (void)moving;
    (void)now_ms;
  }
  /// An input event arrived from a viewer, at epoch microseconds. The capture
  /// keeps it for the pipeline diagnostic and for the input-priority path
  /// that skips the target-fps wait. A future input-priority path can also use
  /// it to wake the capture thread instead of waiting for the timer.
  virtual void note_input(uint64_t input_us) { (void)input_us; }
  /// Epoch microseconds of the newest input event, or 0 before the first one.
  /// The push clock reads this to send at the capture cadence for a moment
  /// after the user acts, instead of holding finished frames until the next
  /// low target-fps tick.
  virtual uint64_t last_input_us() const { return 0; }
  /// stream_epoch_id of the current capture mode; increments on every switch.
  virtual uint32_t stream_epoch() const { return 0; }

  /// Whether a hardware H.264 stream may be used instead. This is the fallback
  /// for viewers that cannot decode AV1 (the browser decodes H.264 through
  /// WebCodecs); AV1 still wins when every viewer can decode it.
  virtual void set_h264_stream_allowed(bool allowed) { (void)allowed; }
  /// Low-delay VP9/VP8 streams (libvpx on the host). Only set while every
  /// live session can decode them.
  /// Start the low-delay stream now and keep it on for `ms`. Used when a
  /// viewer explicitly picks a codec: waiting for the movement rule made the
  /// switch look like it took ten seconds.
  virtual void request_stream(uint64_t ms) { (void)ms; }
  /// True while the capture is (or has just been asked to be) on the stream
  /// path. A session that joins now must wait for a stream keyframe instead of
  /// replaying the tile keyframe, which is the expensive full-screen one.
  virtual bool stream_on() const { return false; }
  /// True while "仅使用视频流" is pinned on and the source is about to produce
  /// stream frames, but has not produced one yet (only the pre-viewer warm-up
  /// tile frame exists). A joining session waits for the stream keyframe
  /// instead of replaying that tile frame. False once the encoder rolled back
  /// (no stream will come), so a host without a usable encoder still falls
  /// back to the tile picture.
  virtual bool stream_fallback_pending() const { return false; }
  /// The label for what the picture path currently uses: "tiles", "av1",
  /// "h264", "vp9" or "vp8". Reported to the viewer in the `session-preset`
  /// reply; advisory, never used to pick an encoder.
  virtual std::string stream_codec_name() const { return "tiles"; }
  /// "Video encoding" mode: the stream is always the picture, no tiles.
  virtual void set_stream_always(bool always) { (void)always; }
  /// True when "仅使用视频流" (stream + auto codec) must use the host's own
  /// backend ladder if the supervisor has not published a viewer plan yet.
  virtual void set_stream_fallback(bool allowed) { (void)allowed; }
  /// Publishes the supervisor's whole codec gate in one step. The fallback
  /// flag lands before the allowed bits so a capture frame can never observe
  /// "allowed set empty + fallback still false", which used to roll the
  /// stream switch back and emit a tile frame in stream mode.
  virtual void set_stream_plan(bool av1, bool vp9, bool vp8, bool h264,
                               bool fallback) {
    set_stream_fallback(fallback);
    set_av1_stream_allowed(av1);
    set_vp9_stream_allowed(vp9);
    set_vp8_stream_allowed(vp8);
    set_h264_stream_allowed(h264);
  }
  /// Host setting: AV1 may be used by the stream fallback ladder.
  virtual void set_av1_enabled(bool enabled) { (void)enabled; }
  /// True when the capture is pinned to the stream while a viewer is
  /// watching, so an encoder-less frame must not be published as tiles.
  virtual bool stream_only_mode() const { return false; }
  /// The user pinned a codec (not "auto"): the adaptive policy must not hand
  /// the picture back to tiles. Unlike set_stream_always, this also ignores
  /// the drag/back-pressure/encoder-timeout vetoes.
  virtual void set_stream_locked(bool locked) { (void)locked; }
  virtual void set_vp9_stream_allowed(bool allowed) { (void)allowed; }
  virtual void set_vp8_stream_allowed(bool allowed) { (void)allowed; }

  /// Monitors this source can capture. Empty means the source is not ready or
  /// does not support selection (clients fall back to the whole screen).
  virtual std::vector<display_info> displays() const { return {}; }
  virtual int current_display() const { return 0; }
  virtual display_info current_display_info() const { return {}; }

  /// Requests a monitor switch. The capture thread applies it and publishes a
  /// keyframe. Returns false for an unknown index.
  virtual bool select_display(int index) {
    return index == 0;
  }

  /// Pops the newest display-layout change observed by the capture thread.
  /// The session supervisor polls this on its own clock; false means the
  /// layout is unchanged since the last call.
  virtual bool take_display_change(display_change_notice& out) {
    (void)out;
    return false;
  }

  /// Change the current display mode. Windows applies it with
  /// ChangeDisplaySettingsEx; this only works when the driver already exposes
  /// the requested mode (virtual display drivers usually do). Returns false
  /// when the platform or driver cannot apply it.
  virtual bool set_display_mode(uint16_t width, uint16_t height) {
    (void)width;
    (void)height;
    return false;
  }

  /// True when set_display_mode() can do something on this backend. The
  /// session advertises this so clients do not offer a resolution menu that
  /// is guaranteed to fail (the secure-desktop, GDI and X11 sources cannot
  /// change the mode).
  virtual bool supports_display_mode() const { return false; }

  /// True when frames come from a real display rather than the test pattern.
  virtual bool is_real() const = 0;

  /// True only for the Windows secure-desktop helper. Normal desktop sessions
  /// prefer DXGI even when the service is installed; the helper is reserved
  /// for Winlogon/the lock screen, where DXGI cannot capture.
  virtual bool is_secure_desktop() const { return false; }

  virtual capture_stats stats() const = 0;

  /// Latest cursor shape and position, or false when the backend cannot report
  /// one (synthetic frames, missing XFixes).
  virtual bool cursor(cursor_snapshot& out) const = 0;

  /// Copy the most recent full screen image as BGRA rows. Used to serve a
  /// tile-level refresh without forcing a keyframe; backends that cannot
  /// provide it return false and the caller falls back to a keyframe.
  virtual bool copy_pixels(std::vector<uint8_t>& out, int& width, int& height) {
    (void)out;
    (void)width;
    (void)height;
    return false;
  }
};

/// Packing granularity chosen by the adaptive tile-pack controller. `cells`
/// sends each changed cell separately, `rects` merges adjacent cells into
/// maximal rectangles, and `full` sends one full-screen keyframe.
enum class tile_pack_strategy : uint8_t {
  cells,
  rects,
  full,
};

/// Shared bookkeeping for concrete sources: latest-frame slot, keyframe
/// request flag, running flag.
class capture_base : public capture_source {
 public:
  explicit capture_base(int fps = 15) : target_fps_(clamp_fps(fps)) {
    pacing_.set_target_fps(target_fps_.load());
  }

  std::shared_ptr<const captured_frame> latest() const override;
  std::shared_ptr<const captured_frame> find(uint32_t seq) const override;
  void request_keyframe() override {
    keyframe_requested_.store(true);
    stream_keyframe_requests_.fetch_add(1, std::memory_order_relaxed);
    // A viewer that joins (or lost the stream) cannot decode a delta: the
    // stream has to restart from a keyframe. The secondary encoder serves its
    // own viewers, so a joining viewer that lands on the secondary rung needs
    // a keyframe from that bitstream too (a secondary built at startup has
    // already consumed its first keyframe).
    stream_keyframe_pending_.store(true);
    secondary_keyframe_pending_.store(true);
  }
  void set_active(bool active) override;
  bool active() const override { return active_.load(); }
  void set_target_fps(int fps) override {
    const int clamped = clamp_fps(fps);
    target_fps_.store(clamped);
    pacing_.set_target_fps(clamped);
  }
  int target_fps() const override { return target_fps_.load(); }
  /// Sampling target after the queue-pressure closed loop (<= target_fps()).
  int pacing_target_fps() const {
    const int base = target_fps_.load();
    const double scale = pacing_.sampling_scale();
    const int scaled = static_cast<int>(base * scale + 0.5);
    return clamp_fps(scaled);
  }
  capture_pacing_policy& pacing_policy() { return pacing_; }
  const capture_pacing_policy& pacing_policy() const { return pacing_; }
  capture_pacing_stats pacing_stats(uint64_t now_us) const {
    return pacing_.snapshot(now_us);
  }
  void set_quality(quality_mode mode) override {
    // Repeated pushes of the same preset (the viewer re-sends it whenever its
    // frame rate changes) must not restart the encoder-quality adaptation,
    // otherwise it never gathers a streak. Only a real change resets it.
    if (quality_.exchange(mode) == mode) return;
    av1_qp_offset_.store(0);
    {
      // A new preset starts at its own initial quality: the controller's
      // offset and auto level from the previous preset do not carry over.
      std::lock_guard<std::mutex> lock(rate_mutex_);
      rate_policy_ = rate_quality_policy{};
      rate_qp_offset_.store(0);
      auto_level_.store(rate_policy_.auto_level);
    }
    av1_downscale_.store(false);
    av1_budget_reset_.store(true);
    // Frames in the replay history were encoded with the previous preset
    // (colour vs monochrome, a different QP). Replaying one into a viewer that
    // has already switched would paint the old look back.
    {
      std::lock_guard<std::mutex> lock(mutex_);
      history_.clear();
      history_bytes_ = 0;
    }
  }
  quality_mode quality() const override { return quality_.load(); }

  /// The preset the capture actually encodes with: "auto" resolves to one of
  /// the ladder levels the viewer's frame rate has settled on.
  quality_mode effective_quality() const {
    const quality_mode mode = quality_.load();
    if (mode != quality_mode::automatic) return mode;
    return auto_ladder_mode(auto_level_.load());
  }
  /// Levels "auto" walks, coarsest first. The monochrome turbo level is
  /// deliberately absent: automatic adjustment must never hand the viewer a
  /// black-and-white picture.
  static quality_mode auto_ladder_mode(int level);
  static constexpr int kAutoLevels = 5;
  int auto_level() const { return auto_level_.load(); }
  /// QP steps the rate controller has moved away from the preset (negative is
  /// sharper). Tests and diagnostics read it.
  int rate_qp_offset() const { return rate_qp_offset_.load(); }

  /// Feeds one viewer-rate sample (about once a second). `demand` says the
  /// host produced frames in the window -- a static screen with no packets is
  /// not a stall and must not change the quality.
  void note_viewer_rate(double fps, int target_fps, bool demand,
                        uint64_t now_ms) override;

  /// Encoding knobs for the active preset. Backends read these on the capture
  /// thread, which is why the preset is an atomic.
  tile_format quality_format() const override {
    // A format the user picked in the toolbar's 图像 slider wins over the
    // preset; 0xff keeps the preset's own choice.
    const unsigned value = stream_format_.load();
    if (value <= static_cast<unsigned>(tile_format::gray8)) {
      return static_cast<tile_format>(value);
    }
    return quality_profile_for(effective_quality()).format;
  }
  /// Recovery paths that build tiles by hand (a tile refresh after a dropped
  /// frame) must use the preset's format, or a monochrome session gets colour
  /// patches painted over it.
  tile_format frame_format() const override { return quality_format(); }
  compression_effort quality_effort() const {
    return quality_profile_for(effective_quality()).effort;
  }
  bool quality_compress() const {
    return quality_profile_for(effective_quality()).compress;
  }
  bool tile_compress_allowed() const override {
    // The `raw` preset deliberately avoids zlib; `--no-compress` is applied
    // by the session options (the base class does not own capture_options).
    return quality_compress();
  }
  /// Apply the preset's bounds to the configured change threshold.
  int quality_change_threshold(int configured) const;

  void set_av1_allowed(bool allowed) override {
    av1_allowed_.store(allowed);
  }
  uint64_t build_time_us() const override { return build_time_us_.load(); }
  void set_av1_settings(const av1_encoding_settings& settings) override {
    std::lock_guard<std::mutex> lock(av1_settings_mutex_);
    av1_settings_ = settings;
  }
  av1_speed_sample measure_av1_speed(int width, int height) override;
  void set_keyframe_interval_ms(int ms) override {
    periodic_keyframe_ms_.store(ms < 0 ? 0 : ms);
  }
  /// The forced cadence; backends fall back to 30 s when this is 0.
  int periodic_keyframe_ms() const { return periodic_keyframe_ms_.load(); }
  /// Encoder to use for this frame, or nullptr when AV1 is off. Only the
  /// capture thread calls this, so the lazily created encoder needs no lock.
  /// A device/speed/thread change recreates it on the next frame.
  av1_encoder* av1_for_frame() {
    if (!av1_allowed_.load()) return nullptr;
    bool resumed = false;
    if (!av1_budget_.allow_av1(monotonic_ms(), resumed)) return nullptr;
    if (resumed) {
      // A retry starts at the coarsest QP the preset allows, so the decision
      // costs a handful of frames rather than a slow minute.
      av1_qp_offset_.store(kMaxAv1QpOffset);
    }
    av1_encoding_settings settings;
    {
      std::lock_guard<std::mutex> lock(av1_settings_mutex_);
      settings = av1_settings_;
    }
    const bool same_config =
        encoder_configured_ && settings.device == encoder_device_ &&
        settings.speed == encoder_speed_ &&
        settings.threads == encoder_threads_;
    if (av1_encoder_ && same_config) return av1_encoder_.get();
    if (!av1_encoder_ && same_config) return nullptr;
    av1_encoder_.reset();
    av1_encoder_config config;
    config.device = settings.device;
    config.speed = settings.speed;
    config.threads = settings.threads;
    std::string error;
    av1_encoder_ = make_av1_encoder(config, &error);
    encoder_configured_ = true;
    encoder_device_ = settings.device;
    encoder_speed_ = settings.speed;
    encoder_threads_ = settings.threads;
    if (!av1_encoder_ && !error.empty()) {
      std::fprintf(stderr, "molink: %s\n", error.c_str());
    }
    return av1_encoder_.get();
  }
  int quality_av1_qp() const {
    av1_encoding_settings settings;
    {
      std::lock_guard<std::mutex> lock(av1_settings_mutex_);
      settings = av1_settings_;
    }
    // An explicit QP is the host owner's choice, so it is taken literally.
    if (settings.qp >= 1 && settings.qp <= 63) return settings.qp;
    const int base = quality_profile_for(effective_quality()).av1_qp;
    // The near-lossless presets keep their QP: that quality is the point of
    // choosing them, and the frame rate controller already reacts to a slow
    // encoder by lowering the rate.
    if (base <= 4) return base;
    // CPU-only hosts cannot encode a sharp 1080p intra frame at the rate the
    // viewer asks for. Raising the QP in small steps trades some sharpness
    // for a picture that actually moves; see note_build_time().
    return (std::min)(base + av1_qp_offset_.load(), kMaxAv1Qp);
  }
  /// QP for the AV1 stream. It deliberately ignores the frame-time
  /// adaptation: every QP change re-initialises the encoder and forces a
  /// keyframe, which would restart the stream again and again.
  int quality_av1_qp_stream() const {
    av1_encoding_settings settings;
    {
      std::lock_guard<std::mutex> lock(av1_settings_mutex_);
      settings = av1_settings_;
    }
    const int explicit_qp = stream_qp_.load();
    const int offset = qos_qp_offset_.load();
    if (explicit_qp >= 1 && explicit_qp <= 63) {
      return (std::min)(63, (std::max)(1, explicit_qp + offset));
    }
    if (settings.qp >= 1 && settings.qp <= 63) {
      return (std::min)(63, (std::max)(1, settings.qp + offset));
    }
    return (std::min)(63, quality_profile_for(effective_quality()).av1_qp +
                              offset);
  }

  /// Toolbar overrides. 0/automatic keeps the quality preset's own value, so
  /// the presets behave exactly as before until a slider is moved.
  int stream_qp() const override { return stream_qp_.load(); }
  int stream_bitrate_kbps() const override {
    return stream_bitrate_kbps_.load();
  }
  int stream_rate_mode_value() const override {
    return stream_rate_mode_.load();
  }
  /// The format override as a tile_format value, or -1 when the preset's own
  /// format applies.
  int stream_format_override() const override {
    const unsigned value = stream_format_.load();
    return value <= static_cast<unsigned>(tile_format::gray8)
               ? static_cast<int>(value)
               : -1;
  }
  void set_stream_qos(double bitrate_scale, int qp_offset,
                      bool force_cbr) override {
    qos_scale_.store((std::min)(2.0, (std::max)(0.25, bitrate_scale)));
    qos_qp_offset_.store((std::min)(12, (std::max)(-4, qp_offset)));
    qos_force_cbr_.store(force_cbr);
  }
  /// The encoder's rate mode for this frame: the user's choice unless the QoS
  /// controller had to pin a hard ceiling.
  stream_rate_mode effective_rate_mode(int budget_kbps) const {
    if (budget_kbps > 0 && qos_force_cbr_.load()) {
      return stream_rate_mode::constant_bitrate;
    }
    return static_cast<stream_rate_mode>(stream_rate_mode_.load());
  }
  double qos_bitrate_scale() const { return qos_scale_.load(); }
  int qos_qp_offset() const { return qos_qp_offset_.load(); }
  bool qos_force_cbr() const { return qos_force_cbr_.load(); }

  void set_stream_overrides(int qp, int bitrate_kbps, int rate_mode,
                            int format) override {
    stream_qp_.store(qp < 0 ? 0 : (qp > 63 ? 63 : qp));
    stream_bitrate_kbps_.store(bitrate_kbps < 0 ? 0 : bitrate_kbps);
    stream_rate_mode_.store(rate_mode < 0 || rate_mode > 2 ? 0 : rate_mode);
    stream_format_.store(format < 0 ? 0xffu : static_cast<unsigned>(format));
  }
  bool quality_av1_grayscale() const {
    return quality_profile_for(effective_quality()).av1_grayscale;
  }
  /// True when screen-sized AV1 rectangles should be encoded at half
  /// resolution. The policy turns this on only after raising the QP was not
  /// enough, and off again when the encoder is comfortably inside the budget.
  bool quality_av1_downscale() const { return av1_downscale_.load(); }
  /// Hysteresis deadline for the full-screen AV1 picture (see encode_options).
  uint64_t* av1_full_screen_until() { return &av1_full_screen_until_us_; }
  /// True when large tile strips should be box-averaged in place: the viewer
  /// is behind and this is the tile path's only lever on bytes per frame.
  bool quality_tile_downscale() const { return tile_downscale_.load(); }

  void set_viewer_pressure(bool pressure) override {
    viewer_pressure_.store(pressure);
  }
  void set_av1_stream_allowed(bool allowed) override {
    if (av1_stream_allowed_.exchange(allowed) != allowed) {
      note_codec_set_changed();
    }
  }
  void set_stream_enter_percent(int percent) override {
    stream_enter_percent_.store(percent);
  }
  void set_switch_inhibited(bool inhibited) override {
    if (inhibited) {
      const uint64_t until =
          monotonic_ms() + static_cast<uint64_t>(switch_inhibit_ms_.load());
      uint64_t previous = switch_inhibit_until_ms_.load();
      while (previous < until &&
             !switch_inhibit_until_ms_.compare_exchange_weak(previous, until)) {
      }
    } else {
      switch_inhibit_until_ms_.store(0);
    }
  }
  void note_pointer(bool button_down, bool moving, uint64_t now_ms) override {
    const uint64_t hold = static_cast<uint64_t>(drag_hold_ms_.load());
    if (button_down) {
      pointer_down_.store(true);
      drag_until_ms_.store(now_ms + hold);
    } else if (!moving) {
      pointer_down_.store(false);
      // Keep the veto through the release so the settle after a drag is not
      // mistaken for a still screen.
      drag_until_ms_.store(now_ms + hold);
    } else if (pointer_down_.load()) {
      drag_until_ms_.store(now_ms + hold);
    }
  }
  void note_input(uint64_t input_us) override {
    // Only the first event of a burst is the trigger. Continuous motion would
    // otherwise keep moving the anchor, and the metric would report "time
    // since the last of 200 motion events" instead of "how long the user's
    // action waited for a picture". The capture consumes it at publish time.
    uint64_t expected = 0;
    pending_input_us_.compare_exchange_strong(expected, input_us);
    last_input_us_.store(input_us);
    notify_wake();
  }
  uint64_t last_input_us() const override { return last_input_us_.load(); }
  uint32_t stream_epoch() const override { return stream_epoch_.load(); }
  void set_stream_always(bool always) override {
    if (stream_always_.exchange(always) == always) return;
    // A mode change is a manual choice: clear the encoder-less latch and let
    // the next frame enter (or leave) without waiting out a cooldown.
    stream_force_latched_.store(false);
    manual_switch_.store(true);
  }
  void set_stream_fallback(bool allowed) override {
    if (stream_fallback_.exchange(allowed) == allowed) return;
    stream_force_latched_.store(false);
    manual_switch_.store(true);
  }
  void set_stream_plan(bool av1, bool vp9, bool vp8, bool h264,
                       bool fallback) override {
    set_stream_fallback(fallback);
    set_av1_stream_allowed(av1);
    set_vp9_stream_allowed(vp9);
    set_vp8_stream_allowed(vp8);
    set_h264_stream_allowed(h264);
  }
  void set_av1_enabled(bool enabled) override {
    if (av1_enabled_.exchange(enabled) == enabled) return;
    stream_force_latched_.store(false);
    manual_switch_.store(true);
  }
  void set_stream_locked(bool locked) override {
    if (stream_locked_.exchange(locked) == locked) return;
    stream_force_latched_.store(false);
    manual_switch_.store(true);
  }
  void request_stream(uint64_t ms) override {
    stream_nudge_until_.store(monotonic_ms() + ms);
    request_keyframe();
  }
  bool stream_on() const override {
    if (stream_nudge_until_.load() > monotonic_ms()) return true;
    return stream_live_.load();
  }
  bool stream_fallback_pending() const override {
    return stream_always_.load() && stream_fallback_.load() &&
           !stream_force_latched_.load();
  }
  std::string stream_codec_name() const override {
    if (!stream_live_.load()) return "tiles";
    switch (static_cast<video_codec>(video_codec_mirror_.load())) {
      case video_codec::av1_stream:
        return "av1";
      case video_codec::h264_stream:
        return "h264";
      case video_codec::vp9_stream:
        return "vp9";
      case video_codec::vp8_stream:
        return "vp8";
      default:
        return "tiles";
    }
  }
  void set_vp9_stream_allowed(bool allowed) override {
    if (vp9_stream_allowed_.exchange(allowed) != allowed) {
      note_codec_set_changed();
    }
  }
  void set_vp8_stream_allowed(bool allowed) override {
    if (vp8_stream_allowed_.exchange(allowed) != allowed) {
      note_codec_set_changed();
    }
  }
  void set_h264_stream_allowed(bool allowed) override {
    if (h264_stream_allowed_.exchange(allowed) != allowed) {
      note_codec_set_changed();
    }
  }
  /// Host-only stream ladder (AV1 > VP9 > VP8 > H.264) cached once per source
  /// from the compiled/available encoder backends. Only called on the capture
  /// thread.
  const std::vector<video_codec>& host_fallback_ladder();
  /// Records the live stream codec for the cross-thread stream_codec_name().
  void set_video_codec(video_codec codec) {
    video_codec_ = codec;
    video_codec_mirror_.store(static_cast<int>(codec),
                              std::memory_order_relaxed);
  }
  /// True when the source is pinned to the stream ("仅使用视频流" or a locked
  /// encoder) while a viewer is watching, so an encode failure must not be
  /// emitted as a tile frame. Before the first viewer joins the warm-up frame
  /// stays on tiles so the welcome can report the screen size without
  /// building a stream encoder.
  bool stream_only_mode() const override {
    // An empty allowed set means the supervisor found no encoder this viewer
    // set can decode (a coverage conflict, or a host without stream encoders):
    // the capture falls back to tiles, so the session must not hold the tile
    // picture back.
    return stream_always_.load() && active_.load() &&
           (av1_stream_allowed_.load() || h264_stream_allowed_.load() ||
            vp9_stream_allowed_.load() || vp8_stream_allowed_.load());
  }
  /// True while the AV1 stream is the active path. The backend should then
  /// publish a frame on every tick, even when nothing changed: a video stream
  /// needs a steady cadence, and a P frame of an unchanged screen costs a few
  /// kilobytes.
  bool stream_active() const { return stream_policy_.streaming; }
  /// Feeds the moving-area policy for this frame. Returns the stream encoder
  /// to use, or null while the frame stays on tiles; `keyframe` asks for a
  /// stream keyframe (the first frame after a switch).
  av1_stream_encoder* stream_for_frame(
      const std::vector<protocol::tile_blob>& tiles, int screen_w,
      int screen_h, bool& keyframe);
  /// Same decision with the moving fraction supplied by the caller. A capture
  /// that is pinned to the stream can skip the per-pixel tile diff and pass
  /// 1.0, which is the expensive half of a GDI frame on Windows 7.
  av1_stream_encoder* stream_for_frame_moving(double moving, int screen_w,
                                              int screen_h, bool& keyframe);
  /// Secondary stream encoder for the next codec on the ladder, or null when
  /// every viewer shares one codec. Built once and kept, so a viewer with a
  /// different codec joins without rebuilding the primary.
  av1_stream_encoder* secondary_stream_encoder(bool& keyframe);
  /// True when a second codec exists for viewers the primary cannot serve.
  bool secondary_stream_possible() const {
    return secondary_available_ && stream_encoder_ != nullptr &&
           video_codec_ != secondary_codec_;
  }
  /// True when AV1 should carry the entire picture instead of only patches.
  bool quality_av1_full_frame() const {
    av1_encoding_settings settings;
    {
      std::lock_guard<std::mutex> lock(av1_settings_mutex_);
      settings = av1_settings_;
    }
    return settings.full_frame;
  }
  int quality_av1_max_area_percent() const {
    av1_encoding_settings settings;
    {
      std::lock_guard<std::mutex> lock(av1_settings_mutex_);
      settings = av1_settings_;
    }
    if (settings.max_area_percent >= 1 &&
        settings.max_area_percent <= 100) {
      return settings.max_area_percent;
    }
    return quality_profile_for(effective_quality()).av1_max_area_percent;
  }

  bool running() const override { return running_.load(); }
  virtual capture_stats stats() const override;
  bool tile_clock(std::vector<uint8_t>& out) override;
  bool tile_seq(std::vector<uint8_t>& out) override;
  /// Current adaptive packing shape, read by backends on the capture thread.
  tile_pack_strategy tile_pack_mode() const {
    return static_cast<tile_pack_strategy>(tile_pack_mode_.load());
  }
  /// Note a test/diagnostic forced build cost so the strategy state machine
  /// reacts the same way as a slow real encode.
  void note_tile_pack_build_us(uint64_t us) {
    tile_pack_forced_build_us_.store(us);
  }
  void request_tiles(const std::vector<tile_rect>& rects) override;
  void note_tile_send(uint64_t bytes, uint64_t send_us) override;

  /// True while a viewer-requested tile refresh has not yet been handed to a
  /// frame builder. Backends check it so a static screen still produces the
  /// heartbeat frame that carries the dirty blocks (at most one second).
  bool tile_refresh_pending() const;
  /// Snapshot the pending refresh rectangles for the capture thread. Cleared
  /// so each request is sent once; @p served_cells gets the covered 128 px
  /// cell count for diagnostics.
  std::vector<tile_dirty_rect> take_tile_refresh(std::size_t* served_cells);
  /// Record timestamps for cells whose newest pixels were captured even
  /// though the frame deliberately withheld them (probe/repair diagnostics).
  void touch_cell_clock(const std::vector<std::pair<int, int>>& cells,
                        uint64_t ts_us, uint32_t seq);

  bool cursor(cursor_snapshot& out) const override;
  bool take_display_change(display_change_notice& out) override;

  /// Keep at most one second of replayable frames, with independent count and
  /// byte bounds so high capture rates or large keyframes cannot grow memory.
  static constexpr uint64_t kHistoryMaxAgeUs = 1000000ULL;
  static constexpr std::size_t kHistoryMaxBytes = 128u * 1024u * 1024u;
  static constexpr std::size_t kHistoryMaxFrames = 60;

 protected:
  static int clamp_fps(int fps) { return fps < 1 ? 1 : (fps > 60 ? 60 : fps); }

  /// Minimum gap between an input-forced capture and the previous one. It is
  /// a soft floor: input may skip the target-fps rate limiter, but never
  /// produces more than ~33 frames a second, which is where the extra frames
  /// stop buying responsiveness.
  static constexpr std::chrono::milliseconds kInputCaptureGap{30};

  /// Epoch microseconds of the first input event since the last published
  /// frame, or 0 when none is pending.
  uint64_t pending_input_us() const { return pending_input_us_.load(); }
  /// True when an input event may start a capture now: one is pending, the
  /// minimum gap has passed, and neither the transport nor the viewer has
  /// told us to slow down.
  bool input_capture_ready(
      std::chrono::steady_clock::time_point last_capture) const;
  /// An input is pending and not vetoed, but the 30 ms gap may not have
  /// passed yet. Backends use this to poll briefly instead of sleeping out a
  /// full target-fps interval.
  bool input_priority_pending() const;
  /// Answers a pending input from a sample that published nothing: the grab
  /// started after the event and the screen had no change to send, so the
  /// event has been served. publish() does this for a frame; a skipped frame
  /// has to do it too, or the input path keeps asking for captures at the
  /// minimum gap for an event the viewer has already seen the result of.
  void note_input_served(uint64_t capture_start_us) {
    const uint64_t input_us = pending_input_us_.load();
    if (input_us == 0 || capture_start_us < input_us) return;
    uint64_t expected = input_us;
    pending_input_us_.compare_exchange_strong(expected, 0);
  }
  /// Sets the flag and wakes a backend sleeping in wait_until().
  void notify_wake();
  /// Sleeps until @p deadline, or earlier when input arrives.
  void wait_until(std::chrono::steady_clock::time_point deadline);
  /// Trigger reason and timestamp for an input-forced frame.
  void note_input_trigger(uint64_t& trigger_us, capture_trigger& trigger) const;

  void publish(std::shared_ptr<captured_frame> frame);
  /// Starts/stops the shared encoder worker used by backends that separate
  /// sampling from encoding. The worker picks samples at the waterline depth
  /// and calls encode_sample().
  void start_pacing_worker();
  void stop_pacing_worker();
  /// Sampler side: pushes one raw sample into the bounded queue (keeps newest).
  void submit_sample(capture_sample sample);
  /// Encoder side: encodes the chosen sample. Backends that use the worker
  /// override this; the default ignores the sample.
  virtual bool encode_sample(const capture_sample& sample) {
    (void)sample;
    return false;
  }
  /// Records the CPU time spent building/encoding one frame (EMA, 1/8 weight).
  void note_build_time(uint64_t us);
  /// Updates the per-cell freshness grid from a published frame's tiles.
  void update_cell_clock(const captured_frame& frame);
  /// Records one tile frame's packing cost and runs the adaptive strategy
  /// state machine (cells -> rects -> full and back down).
  void note_tile_pack_metrics(const captured_frame& frame);
  void note_grab(bool full, uint16_t dirty_w, uint16_t dirty_h);
  /// Count a slot the source ruled out without reading the screen.
  void note_grab_skip();
  /// What the damage source reported for this slot: how many rectangles and
  /// the area of their union. Backends without a damage source leave it at
  /// zero, which the stats read as "no damage report".
  void note_damage(uint32_t rects, uint64_t union_area);
  /// Tiles compared on the last published frame and the screen's tile count;
  /// a damage-limited frame compares only the overlapping ones.
  void note_tile_scan(uint32_t scanned, uint32_t total);
  void set_cursor(cursor_snapshot snapshot);
  /// Records a layout change for the supervisor. A newer change replaces an
  /// older unread one.
  void note_display_change(display_change_notice notice);

  mutable std::mutex mutex_;
  std::shared_ptr<const captured_frame> latest_;
  std::deque<std::shared_ptr<const captured_frame>> history_;
  std::size_t history_bytes_ = 0;

  mutable std::mutex cursor_mutex_;
  cursor_snapshot cursor_;
  mutable std::mutex display_notice_mutex_;
  display_change_notice pending_display_change_;
  bool has_display_change_ = false;
  std::atomic<bool> keyframe_requested_{false};
  std::atomic<bool> active_{false};
  std::atomic<bool> running_{false};
  std::atomic<int> target_fps_{15};
  std::atomic<quality_mode> quality_{quality_mode::balanced};
  std::atomic<int> stream_qp_{0};
  std::atomic<int> stream_bitrate_kbps_{0};
  std::atomic<int> stream_rate_mode_{0};
  /// 0xff = follow the preset.
  std::atomic<unsigned> stream_format_{0xffu};
  /// QoS weights layered on top of the user's anchors.
  std::atomic<double> qos_scale_{1.0};
  std::atomic<int> qos_qp_offset_{0};
  std::atomic<bool> qos_force_cbr_{false};
  /// Rate-driven quality controller (see rate_quality_policy). Written by the
  /// supervisor thread, read by the capture thread through the atomics.
  std::mutex rate_mutex_;
  rate_quality_policy rate_policy_;
  std::atomic<int> rate_qp_offset_{0};
  std::atomic<int> auto_level_{1};
  /// The viewer cannot keep up while frames are actually being produced.
  /// The stream policy switches to the video stream on it, because a
  /// stalling tile path is usually a bandwidth limit and the stream is
  /// the cheaper encoding.
  std::atomic<bool> rate_starved_{false};
  int starved_streak_ = 0;
  std::atomic<bool> av1_allowed_{false};
  /// EMA of the build+encode time, read by the session layer.
  std::atomic<uint64_t> build_time_us_{0};
  /// Extra AV1 QP on top of the preset when the encoder misses the frame
  /// budget; 0 means the preset's own quality.
  std::atomic<int> av1_qp_offset_{0};
  /// Halve large AV1 rectangles while the encoder cannot meet the budget.
  std::atomic<bool> av1_downscale_{false};
  /// Keeps a video in full-screen AV1 mode for a moment after it pauses.
  uint64_t av1_full_screen_until_us_ = 0;
  /// Tile <-> AV1 stream hand-over, fed once per frame.
  stream_policy stream_policy_;
  /// Sampling -> encoding waterline state: depth, queue depth, picked-frame
  /// age, sampled/encoded rates. Fed by each backend's sampler/encoder pair.
  capture_pacing_policy pacing_;
  /// Raw sample queue between a backend's sampling loop and the worker.
  std::mutex sample_queue_mutex_;
  std::condition_variable sample_queue_cv_;
  std::deque<capture_sample> sample_queue_;
  std::size_t sample_queue_bytes_ = 0;
  uint64_t sample_seq_counter_ = 0;
  int64_t last_picked_sample_seq_ = -1;
  std::thread pacing_worker_;
  std::atomic<bool> pacing_worker_running_{false};
  static constexpr std::size_t kSampleQueueMaxBytes =
      128u * 1024u * 1024u;
  /// Mirror of stream_policy_.epoch() for other threads (session layer).
  std::atomic<uint32_t> stream_epoch_{0};
  /// Adaptive switching stands down until this deadline: a send was refused,
  /// so the transport is backed up and a keyframe would only deepen it.
  std::atomic<uint64_t> switch_inhibit_until_ms_{0};
  std::atomic<int> switch_inhibit_ms_{1500};
  /// Pointer drag latch: while a primary button is down (and just after it is
  /// released) the tile <-> stream decision is frozen.
  std::atomic<bool> pointer_down_{false};
  std::atomic<uint64_t> drag_until_ms_{0};
  std::atomic<int> drag_hold_ms_{300};
  /// The first input event since the last published frame, epoch
  /// microseconds, for the input-to-capture delay and input-priority capture.
  std::atomic<uint64_t> pending_input_us_{0};
  /// Newest input, epoch microseconds. Unlike the pending value this is not
  /// consumed, so the push clock can keep a short "user is active" window.
  std::atomic<uint64_t> last_input_us_{0};
  /// Backends sleep between frames on the target-fps clock; an input event
  /// wakes that sleep so the next grab does not wait out a 5 fps interval.
  std::mutex wake_mutex_;
  std::condition_variable wake_cv_;
  bool wake_pending_ = false;
  /// Env overrides for the hysteresis/timing are applied once per source.
  bool stream_config_loaded_ = false;
  std::shared_ptr<av1_stream_encoder> stream_encoder_;
  /// Second codec kept warm so a viewer that cannot decode the primary still
  /// gets a stream instead of forcing everybody onto a new encoder.
  std::shared_ptr<av1_stream_encoder> stream_encoder_secondary_;
  std::atomic<bool> secondary_keyframe_pending_{false};
  bool secondary_available_ = false;
  video_codec secondary_codec_ = video_codec::vp9_stream;
  /// Rungs of the last ladder, in preference order, so the secondary encoder
  /// can skip a codec this build cannot encode and take the next one.
  std::vector<video_codec> ladder_;
  std::set<video_codec> secondary_failed_;
  /// Make-before-break: while the new codec's encoder is being built, the
  /// old one keeps producing frames. The swap happens on the next frame.
  std::shared_ptr<av1_stream_encoder> stream_encoder_next_;
  video_codec next_codec_ = video_codec::av1_stream;
  bool switch_pending_ = false;
  /// Bitrate ceiling the live encoder was built with, and the one the encoder
  /// being prepared for the swap gets. A preset or fps change moves the
  /// budget, and the encoder is rebuilt to honour it.
  int applied_budget_kbps_ = -1;
  int next_budget_kbps_ = -1;
  /// A viewer plan changed which codecs are allowed. If the forced stream had
  /// latched on tiles after an encoder-less rollback, the new configuration is
  /// a reason to try once immediately; ordinary plan flaps while streaming
  /// never reach the latch.
  void note_codec_set_changed() {
    if (stream_force_latched_.exchange(false)) manual_switch_.store(true);
  }

  /// Codec the live stream encoder produces; a viewer set that changes which
  /// codec is decodable rebuilds the encoder.
  video_codec video_codec_ = video_codec::av1_stream;
  std::atomic<int> video_codec_mirror_{
      static_cast<int>(video_codec::av1_stream)};
  /// Earliest time to try creating a stream encoder again after a failure
  /// (0 = no pending cooldown).
  uint64_t encoder_retry_at_ms_ = 0;
  std::atomic<bool> av1_stream_allowed_{false};
  /// Host setting: how much of the screen must move before the stream takes
  /// over (1..100, default 15). Applied on the capture thread.
  std::atomic<int> stream_enter_percent_{15};
  /// Threshold the policy currently holds, so the setting is applied once.
  double applied_enter_fraction_ = 0.15;
  /// The policy is producing stream frames (mirrored for other threads).
  std::atomic<bool> stream_live_{false};
  std::atomic<bool> h264_stream_allowed_{false};
  std::atomic<bool> vp9_stream_allowed_{false};
  std::atomic<bool> vp8_stream_allowed_{false};
  /// Streaming is forced until this monotonic deadline (codec switch).
  std::atomic<uint64_t> stream_nudge_until_{0};
  std::atomic<bool> stream_always_{false};
  /// "仅使用视频流" (stream mode with auto codec): use the host ladder when
  /// the supervisor has not supplied a decodable plan yet.
  std::atomic<bool> stream_fallback_{false};
  /// Host AV1 switch for the fallback ladder (default matches settings).
  std::atomic<bool> av1_enabled_{true};
  /// Latched after a forced stream failed to build any encoder: stay on tiles
  /// instead of force -> rollback -> epoch++ on every frame/cooldown.
  std::atomic<bool> stream_force_latched_{false};
  /// One-shot override from a mode/codec change; lets the next entry skip the
  /// rollback cooldown, exactly like a manual switch.
  std::atomic<bool> manual_switch_{false};
  /// Cached host backend capabilities for the fallback ladder.
  bool host_backends_cached_ = false;
  bool host_has_av1_stream_ = false;
  bool host_has_h264_stream_ = false;
  bool host_has_vp9_stream_ = false;
  bool host_has_vp8_stream_ = false;
  bool host_fallback_ladder_cache_clear_ = true;
  bool host_fallback_ladder_av1_ = true;
  std::vector<video_codec> host_fallback_ladder_cache_;
  /// An explicit encoder is pinned: keep streaming whatever the content,
  /// drag, send backlog or encoder latency says. Only a codec change clears
  /// this.
  std::atomic<bool> stream_locked_{false};
  std::atomic<bool> stream_keyframe_pending_{true};
  /// Diagnostics for #512: how many stream keyframes the sessions asked for
  /// and how many the capture actually started. A restart path that asks every
  /// tick while far fewer keyframes appear is a supply limit, not a clock one.
  std::atomic<uint64_t> stream_keyframe_requests_{0};
  std::atomic<uint64_t> stream_keyframe_starts_{0};
  /// A viewer is behind; box-average large tiles and stop lifting the AV1
  /// downscale while it lasts.
  std::atomic<bool> viewer_pressure_{false};
  std::atomic<bool> tile_downscale_{false};
  /// State for the "give AV1 up, send tiles" decision. Only the capture
  /// thread touches it; a preset change asks for a reset.
  av1_budget_policy av1_budget_;
  std::atomic<bool> av1_budget_reset_{false};
  /// Forced keyframe cadence; 0 means the backends' 30 s safety refresh only.
  std::atomic<int> periodic_keyframe_ms_{120000};
  /// Settings arrive from the API thread; the capture thread copies them.
  mutable std::mutex av1_settings_mutex_;
  av1_encoding_settings av1_settings_;
  /// Last CPU AV1 speed sample, kept per screen size and preset so the
  /// measurement (a blocking few frames) runs once per session shape.
  std::mutex av1_speed_mutex_;
  av1_speed_sample av1_speed_sample_;
  std::string av1_speed_key_;
  /// Created lazily on the capture thread the first time AV1 is allowed.
  std::shared_ptr<av1_encoder> av1_encoder_;
  /// The configuration the current encoder (or failed attempt) was built for.
  bool encoder_configured_ = false;
  std::string encoder_device_;
  std::string encoder_speed_;
  int encoder_threads_ = 0;
  /// Newest capture timestamp per 128 px cell, protected by mutex_.
  std::vector<uint64_t> cell_clock_;
  /// Newest capture sequence per 128 px cell: the exact "you have this cell up
  /// to frame N" reference clients acknowledge against.
  std::vector<uint32_t> cell_seq_;
  uint16_t clock_cols_ = 0;
  uint16_t clock_rows_ = 0;
  /// Viewer-requested refresh rectangles waiting for the next normal frame.
  mutable std::mutex tile_refresh_mutex_;
  std::vector<tile_dirty_rect> tile_refresh_rects_;
  std::atomic<bool> tile_refresh_pending_{false};
  std::atomic<uint64_t> tile_refresh_served_cells_{0};
  /// Adaptive tile-pack policy state (capture thread, published to readers).
  std::atomic<uint8_t> tile_pack_mode_{
      static_cast<uint8_t>(tile_pack_strategy::rects)};
  std::atomic<uint64_t> tile_pack_forced_build_us_{0};
  double tile_pack_baseline_ = 0.0;
  double tile_pack_ratio_ema_ = 0.0;
  int tile_pack_high_streak_ = 0;
  int tile_pack_low_streak_ = 0;
  uint32_t tile_pack_switches_ = 0;
  uint64_t tile_pack_last_log_ms_ = 0;
  double tile_send_bps_ = 4.0 * 1024.0 * 1024.0;
  std::string tile_pack_reason_ = "initial";
  std::atomic<uint64_t> stat_frames_{0};
  std::atomic<uint64_t> stat_keyframes_{0};
  std::atomic<uint64_t> stat_full_grabs_{0};
  std::atomic<uint64_t> stat_rect_grabs_{0};
  std::atomic<uint64_t> stat_grab_skips_{0};
  std::atomic<uint64_t> stat_bytes_{0};
  std::atomic<uint16_t> stat_dirty_w_{0};
  std::atomic<uint16_t> stat_dirty_h_{0};
  std::atomic<uint32_t> stat_tile_scan_{0};
  std::atomic<uint32_t> stat_tile_total_{0};
  std::atomic<uint32_t> stat_damage_rects_{0};
  std::atomic<uint64_t> stat_damage_area_{0};
};

/// Returns nullptr when the build has no X11 support.
std::unique_ptr<capture_source> make_x11_capture(const capture_options& options);

/// Wayland capture through xdg-desktop-portal ScreenCast and PipeWire.
/// Returns nullptr when the build lacks the portal/PipeWire dependencies.
std::unique_ptr<capture_source> make_wayland_capture(
    const capture_options& options);

/// Returns nullptr when the build does not target Windows.
std::unique_ptr<capture_source> make_windows_capture(
    const capture_options& options);

/// BitBlt fallback for Windows 7, which predates DXGI Desktop Duplication.
/// Returns nullptr when the build does not target Windows.
std::unique_ptr<capture_source> make_windows_gdi_capture(
    const capture_options& options);

/// Returns nullptr when the build does not target macOS.
std::unique_ptr<capture_source> make_macos_capture(
    const capture_options& options);
std::unique_ptr<capture_source> make_synthetic_capture(const capture_options& options);

/// Starts a real display source when possible, otherwise the synthetic one.
/// `note` always receives a human-readable description for logs and /api/info.
std::shared_ptr<capture_source> start_capture(const capture_options& options,
                                              bool allow_display,
                                              std::string& note);

}  // namespace molink
