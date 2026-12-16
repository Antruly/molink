#include "stats/host_stats.h"

#include "protocol/channel_set.h"

namespace molink {

channel_state channel_state_from_mask(uint32_t mask) {
  channel_state out;
  out.video = protocol::channel_enabled(mask, protocol::session_channel::video);
  out.audio = protocol::channel_enabled(mask, protocol::session_channel::audio);
  out.input = protocol::channel_enabled(mask, protocol::session_channel::input);
  out.clipboard =
      protocol::channel_enabled(mask, protocol::session_channel::clipboard);
  out.files = protocol::channel_enabled(mask, protocol::session_channel::files);
  out.chat = protocol::channel_enabled(mask, protocol::session_channel::chat);
  out.terminal =
      protocol::channel_enabled(mask, protocol::session_channel::terminal);
  return out;
}

host_stats summarise(const host_stats_input& input) {
  host_stats out;
  out.uptime_ms = input.uptime_ms;
  out.sessions = input.sessions;
  out.authenticated_sessions = input.authenticated_sessions;
  out.rss_bytes = input.rss_bytes;
  out.rss_peak_bytes = input.rss_peak_bytes;
  out.cpu_percent = input.cpu_percent;
  out.cpu_measured = input.cpu_measured;

  const pipeline_snapshot& p = input.pipeline;
  out.captured = p.captured;
  out.encoded = p.encoded;
  out.sent = p.sent;
  out.dropped = p.dropped;
  out.bytes = p.bytes;
  out.queue_depth = p.queue_depth;
  out.age_p95_us = p.age_p95_us;
  out.encode_p95_us = p.encode_p95_us;
  out.grab_p95_us = p.grab_p95_us;
  out.grab_max_us = p.grab_max_us;
  out.grabs = p.grabs;
  out.grab_skips = p.grab_skips;
  out.since_frame_ms = p.since_frame_us / 1000;
  out.since_read_ms = p.since_read_us / 1000;
  out.window_us = p.window_us;
  out.kbps = p.kbps;
  out.measured = p.window_us > 0;

  if (p.window_us > 0) {
    const double seconds = static_cast<double>(p.window_us) / 1000000.0;
    out.capture_fps = static_cast<double>(p.captured) / seconds;
    out.encode_fps = static_cast<double>(p.encoded) / seconds;
  }

  const uint64_t produced = p.encoded + p.dropped;
  if (produced > 0) {
    out.drop_ratio = static_cast<double>(p.dropped) /
                     static_cast<double>(produced);
  }
  return out;
}

}  // namespace molink
