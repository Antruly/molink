#pragma once

#include <cstdint>

#include "capture/pipeline_stats.h"

namespace molink {

/// One session's negotiated channel set reduced to the names the stats
/// panel shows. `false` means the viewer did not ask for that channel (or the
/// host refused it), not that it is broken.
struct channel_state {
  bool video = false;
  bool audio = false;
  bool input = false;
  bool clipboard = false;
  bool files = false;
  bool chat = false;
  bool terminal = false;
};

channel_state channel_state_from_mask(uint32_t mask);

/// Everything a host-wide stats view needs, all from one capture window plus
/// the live session count. Derived numbers are plain arithmetic so the panel
/// and the `video.pipeline` line always agree.
struct host_stats {
  uint64_t uptime_ms = 0;
  uint32_t sessions = 0;
  uint32_t authenticated_sessions = 0;
  /// Resident set of the host process. 0 on a platform that cannot report it,
  /// so the panel can tell "unknown" from "empty".
  uint64_t rss_bytes = 0;
  /// High-water mark of the resident set since the host started. 0 when the
  /// platform cannot report it; otherwise >= `rss_bytes` for the same sample.
  uint64_t rss_peak_bytes = 0;
  /// Share of one core the host process used over the last sampling interval,
  /// so 250 means two and a half cores busy. 0 is a real idle value, which is
  /// why `cpu_measured` exists.
  double cpu_percent = 0.0;
  bool cpu_measured = false;
  uint64_t captured = 0;
  uint64_t encoded = 0;
  uint64_t sent = 0;
  uint64_t dropped = 0;
  uint64_t bytes = 0;
  uint64_t queue_depth = 0;
  uint64_t age_p95_us = 0;
  uint64_t encode_p95_us = 0;
  /// Backend screen-read time over the window, from the same samples the
  /// `video.pipeline` line and the panel show. 0 when the backend does not
  /// measure grabs.
  uint64_t grab_p95_us = 0;
  uint64_t grab_max_us = 0;
  uint64_t grabs = 0;
  /// Slots the backend ruled out before reading the screen (X11 damage
  /// watch). 0 means the backend cannot answer, not that it never skips.
  uint64_t grab_skips = 0;
  /// Age of the newest published frame over the window, in milliseconds. 0
  /// means no frame has been published since the host started. A still desktop
  /// grows this without being broken; `since_read_ms` is the other half.
  uint64_t since_frame_ms = 0;
  /// Age of the last screen read the backend attempted (published frame or
  /// ruled-out slot), in milliseconds. On X11 the 1 s floor keeps it under a
  /// second while the loop is alive.
  uint64_t since_read_ms = 0;
  uint64_t window_us = 0;
  /// Captured frames per second over the window.
  double capture_fps = 0.0;
  /// Frames that completed an encode, per second.
  double encode_fps = 0.0;
  /// Wire bits per second, as the pipeline already reports.
  double kbps = 0.0;
  /// Skipped frames as a share of the frames this window could have sent
  /// (encoded + dropped). 0 when nothing was produced.
  double drop_ratio = 0.0;
  /// False before the first frame of the window, so an idle host reports no
  /// rate instead of a fabricated zero-length window.
  bool measured = false;
};

struct host_stats_input {
  uint64_t uptime_ms = 0;
  uint32_t sessions = 0;
  uint32_t authenticated_sessions = 0;
  uint64_t rss_bytes = 0;
  uint64_t rss_peak_bytes = 0;
  double cpu_percent = 0.0;
  bool cpu_measured = false;
  pipeline_snapshot pipeline;
};

host_stats summarise(const host_stats_input& input);

}  // namespace molink
