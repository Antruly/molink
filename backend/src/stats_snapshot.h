#pragma once

#include <cstdint>
#include <string>
#include <vector>

#include "capture/pipeline_stats.h"
#include "protocol/channel_set.h"

namespace molink {

/// One viewer row in the host stats snapshot. The panel reads this instead of
/// parsing diagnostics; values are copied from the registry record when the
/// request is served, so this struct carries no registry pointer and stays
/// platform- and transport-independent.
struct session_stats_row {
  uint32_t id = 0;
  std::string intent;
  std::string client;
  bool authenticated = false;
  uint32_t channels = 0;
  /// Comma-separated channel names this session may use, from
  /// `protocol::channel_list_string`; "none" when the viewer declared none.
  std::string channel_names;
  uint64_t frames_sent = 0;
  /// Viewer-reported paint rate and round-trip time, shown only while fresh.
  double viewer_fps = 0.0;
  double rtt_ms = 0.0;
  bool viewer_fresh = false;
};

/// What the host is doing, for the statistics panel. Derived numbers (fps,
/// drop percentage, rounding) are computed here so the HTTP route and the
/// tests cannot disagree about them.
struct host_stats_snapshot {
  uint64_t window_ms = 0;
  uint64_t frames_captured = 0;
  uint64_t frames_encoded = 0;
  uint64_t frames_sent = 0;
  uint64_t frames_dropped = 0;
  uint64_t queue_depth = 0;
  /// Frames per second over the sampled window, one decimal place.
  double capture_fps = 0.0;
  double send_fps = 0.0;
  /// Wire rate of the window, one decimal place.
  double kbps = 0.0;
  /// Dropped / (captured + dropped) as a percentage, one decimal place.
  double drop_percent = 0.0;
  uint64_t age_p95_ms = 0;
  uint64_t encode_p95_us = 0;
  int target_fps = 0;
  /// What this host can carry right now (terminal is dropped when the feature
  /// is off, matching what `welcome.channels` reports).
  uint32_t host_channels = 0;
  std::string host_channel_names;
  std::vector<session_stats_row> sessions;
};

/// A viewer that stopped reporting must not keep a stale fps or RTT on screen.
inline constexpr uint64_t kViewerStatsTtlMs = 5000;

/// Registry-free input for one session. The caller copies these fields from a
/// `session_info` snapshot; the module must not depend on the registry.
struct session_stats_input {
  uint32_t id = 0;
  std::string intent;
  std::string client;
  bool authenticated = false;
  uint32_t channels = 0;
  uint64_t frames_sent = 0;
  double viewer_fps = 0.0;
  double rtt_ms = 0.0;
  uint64_t viewer_stats_ms = 0;
};

/// The channel mask this host serves. `terminal` is part of the vocabulary but
/// only advertised while the remote-terminal setting is on; every other
/// channel is always served.
uint32_t host_channel_mask(bool terminal_enabled);

/// Reduce a capture window and the live sessions into the panel snapshot.
/// @p now_ms must come from the same clock the viewer stats were stamped with
/// (monotonic milliseconds). A session whose viewer numbers are older than
/// `kViewerStatsTtlMs` keeps `viewer_fresh=false` and zeroed values.
host_stats_snapshot summarize(const pipeline_snapshot& window,
                              const std::vector<session_stats_input>& sessions,
                              bool terminal_enabled, int target_fps,
                              uint64_t now_ms);

}  // namespace molink
