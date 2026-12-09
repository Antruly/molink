#include "stats/stream_rate.h"

namespace molink {

uint32_t fold_byte_rate(byte_rate_window& window, uint64_t bytes,
                        uint64_t now_ms, uint64_t window_ms) {
  if (!window.started || now_ms < window.started_ms) {
    window.started = true;
    window.started_ms = now_ms;
    window.bytes = 0;
  }
  window.bytes += bytes;
  const uint64_t span = now_ms - window.started_ms;
  if (span >= window_ms) {
    // Kilobits per second over the span that just closed: one byte per
    // millisecond is eight kilobits per second. Half-span rounding, so 1500
    // bytes in 2000 ms reads as 6 kbps and not 5.
    window.kbps = static_cast<uint32_t>((window.bytes * 8 + span / 2) / span);
    window.closed_ms = now_ms;
    window.started_ms = now_ms;
    window.bytes = 0;
  }
  return window.kbps;
}

uint32_t byte_rate_kbps(const byte_rate_window& window, uint64_t now_ms,
                        uint64_t stale_ms) {
  if (window.closed_ms == 0) return 0;
  if (now_ms < window.closed_ms) return 0;
  if (now_ms - window.closed_ms > stale_ms) return 0;
  return window.kbps;
}

void note_byte_rate(byte_rate_state& state, uint64_t bytes, uint64_t now_ms) {
  std::lock_guard<std::mutex> lock(state.mu);
  fold_byte_rate(state.window, bytes, now_ms);
}

std::optional<uint32_t> read_byte_rate(const byte_rate_state& state,
                                       uint64_t now_ms, uint64_t stale_ms) {
  std::lock_guard<std::mutex> lock(state.mu);
  if (state.window.closed_ms == 0) return std::nullopt;
  return byte_rate_kbps(state.window, now_ms, stale_ms);
}

}  // namespace molink
