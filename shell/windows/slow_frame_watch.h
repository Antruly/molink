// Slow-frame watermark timing for the native viewer.
//
// Mirrors frontend/src/lib/viewer-state.ts: "no new picture" is never an
// error. While the session is connected the viewer keeps the last picture on
// screen; once five seconds pass without a new real picture frame a
// translucent watermark explains that the host's sampling is slow. Empty
// heartbeat frames and keyframe waits do not refresh the clock; a new picture
// frame clears the watermark immediately. Kept free of Win32 so Linux tests
// and the Windows shell share the same rule.
#pragma once

#include <cstdint>

namespace molink::native::watch {

/// How long after the last real picture frame the watermark appears.
inline constexpr uint64_t kSlowFrameWatermarkMs = 5000;

/// Exact zh-CN copy required on the picture after the threshold.
inline constexpr wchar_t kSlowFrameWatermarkText[] =
    L"对方采样性能过低，建议降低画质或帧率";

/// connected: the session is accepted and live (not connecting/reconnecting).
/// since_last_frame_ms: elapsed time since the last real picture frame, or
/// since the session was accepted when no picture has arrived yet.
inline bool should_show_slow_frame_watermark(
    bool connected, uint64_t since_last_frame_ms,
    uint64_t threshold_ms = kSlowFrameWatermarkMs) {
  return connected && since_last_frame_ms >= threshold_ms;
}

/// Tracks the clock behind the watermark without ever decoding or timing
/// empty frames. `note_connected` starts the clock at welcome when no picture
/// exists yet (like the Web's ViewerStateTracker.connected), `note_picture`
/// restarts it for a real frame, and `reset` is called for a fresh connection.
class slow_frame_watch {
 public:
  void reset() {
    started_ = false;
    last_picture_ms_ = 0;
  }

  /// The session reached `welcome`. Only starts the clock if no picture has
  /// been recorded for this connection; repeated calls never reset it.
  void note_connected(uint64_t now_ms) {
    if (started_) return;
    started_ = true;
    last_picture_ms_ = now_ms;
  }

  /// A real picture frame was painted: restart the watermark clock.
  void note_picture(uint64_t now_ms) {
    started_ = true;
    last_picture_ms_ = now_ms;
  }

  bool started() const { return started_; }
  uint64_t last_picture_ms() const { return last_picture_ms_; }

  uint64_t elapsed_ms(uint64_t now_ms) const {
    if (!started_ || now_ms <= last_picture_ms_) return 0;
    return now_ms - last_picture_ms_;
  }

  bool should_show(bool connected, uint64_t now_ms,
                   uint64_t threshold_ms = kSlowFrameWatermarkMs) const {
    if (!started_) return false;
    return should_show_slow_frame_watermark(connected, elapsed_ms(now_ms),
                                            threshold_ms);
  }

 private:
  bool started_ = false;
  uint64_t last_picture_ms_ = 0;
};

}  // namespace molink::native::watch
