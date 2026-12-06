#include "stats_snapshot.h"

#include <algorithm>
#include <cmath>

namespace molink {
namespace {

/// One decimal place, the same rounding the `video.pipeline` line uses so the
/// panel and the log cannot disagree about a rate.
double round1(double value) { return std::round(value * 10.0) / 10.0; }

double per_second(uint64_t count, uint64_t window_us) {
  if (window_us == 0) return 0.0;
  return round1(static_cast<double>(count) * 1000000.0 /
                static_cast<double>(window_us));
}

}  // namespace

uint32_t host_channel_mask(bool terminal_enabled) {
  uint32_t mask = protocol::kHostChannels;
  if (!terminal_enabled) {
    mask &= ~protocol::channel_bit(protocol::session_channel::terminal);
  }
  return mask;
}

host_stats_snapshot summarize(const pipeline_snapshot& window,
                              const std::vector<session_stats_input>& sessions,
                              bool terminal_enabled, int target_fps,
                              uint64_t now_ms) {
  host_stats_snapshot out;
  out.window_ms = window.window_us / 1000;
  out.frames_captured = window.captured;
  out.frames_encoded = window.encoded;
  out.frames_sent = window.sent;
  out.frames_dropped = window.dropped;
  out.queue_depth = window.queue_depth;
  out.capture_fps = per_second(window.captured, window.window_us);
  out.send_fps = per_second(window.sent, window.window_us);
  out.kbps = round1(window.kbps);
  const uint64_t attempts = window.captured + window.dropped;
  out.drop_percent =
      attempts == 0
          ? 0.0
          : round1(100.0 * static_cast<double>(window.dropped) /
                   static_cast<double>(attempts));
  out.age_p95_ms = window.age_p95_us / 1000;
  out.encode_p95_us = window.encode_p95_us;
  out.target_fps = target_fps;
  out.host_channels = host_channel_mask(terminal_enabled);
  out.host_channel_names =
      protocol::channel_list_string(out.host_channels);

  out.sessions.reserve(sessions.size());
  for (const session_stats_input& input : sessions) {
    session_stats_row row;
    row.id = input.id;
    row.intent = input.intent;
    row.client = input.client;
    row.authenticated = input.authenticated;
    row.channels = input.channels;
    row.channel_names = protocol::channel_list_string(input.channels);
    row.frames_sent = input.frames_sent;
    // The viewer stamps its report with the monotonic clock; a report from a
    // viewer whose clock sample is ahead (or zero) is treated as absent, never
    // as "just now".
    const bool fresh =
        input.viewer_stats_ms != 0 && now_ms >= input.viewer_stats_ms &&
        now_ms - input.viewer_stats_ms <= kViewerStatsTtlMs;
    if (fresh) {
      row.viewer_fps = round1(std::max(0.0, input.viewer_fps));
      row.rtt_ms = round1(std::max(0.0, input.rtt_ms));
    }
    row.viewer_fresh = fresh;
    out.sessions.push_back(std::move(row));
  }
  return out;
}

}  // namespace molink
