#pragma once

#include <cstdint>
#include <mutex>
#include <optional>

namespace molink {

/// One viewer's outgoing video bytes folded into fixed windows. The lifetime
/// `stream_bytes` total cannot say what the viewer is receiving *now*: a
/// viewer whose ladder step or encoder was just switched looks identical to
/// one that has been streaming steadily since it connected. A closed window
/// can, without the stats panel having to keep its own history.
struct byte_rate_window {
  /// True once the first byte has been folded in. A timestamp alone cannot say
  /// that, because a monotonic clock legitimately reads zero shortly after
  /// boot.
  bool started = false;
  /// When the open window began.
  uint64_t started_ms = 0;
  /// Bytes folded since `started_ms`.
  uint64_t bytes = 0;
  /// Bits per second over the last closed window; 0 until one closes.
  uint32_t kbps = 0;
  /// When `kbps` was published; 0 means it never was.
  uint64_t closed_ms = 0;
};

/// Two seconds: long enough that a static screen's single refresh frame does
/// not read as the steady rate, short enough that a viewer still falling
/// behind shows up while it is happening.
inline constexpr uint64_t kWireRateWindowMs = 2'000;

/// A window closed longer ago than this is no longer "now". A live stream
/// sends something every couple of seconds even when the screen is static, so
/// silence this long means the stream stopped and the last healthy number
/// must not be reported as current.
inline constexpr uint64_t kWireRateStaleMs = 5'000;

/// Folds `bytes` into the open window and closes it once it spans `window_ms`,
/// publishing bits per second. Returns the current `kbps` (0 until the first
/// window closes). A clock that went backwards restarts the window instead of
/// producing a negative span.
uint32_t fold_byte_rate(byte_rate_window& window, uint64_t bytes,
                        uint64_t now_ms,
                        uint64_t window_ms = kWireRateWindowMs);

/// The published rate, or 0 when no window has closed, the clock went
/// backwards, or the newest window is stale.
uint32_t byte_rate_kbps(const byte_rate_window& window, uint64_t now_ms,
                        uint64_t stale_ms = kWireRateStaleMs);

/// Window plus the lock the send path and the stats route share: the app loop
/// writes it, `/api/stats` reads it from an HTTP worker.
struct byte_rate_state {
  mutable std::mutex mu;
  byte_rate_window window;
};

/// Thread-safe fold of `bytes` into `state`.
void note_byte_rate(byte_rate_state& state, uint64_t bytes, uint64_t now_ms);

/// Thread-safe read. Nothing until a window has closed, so a session that has
/// not sent video yet is not mistaken for one sending zero bits.
std::optional<uint32_t> read_byte_rate(const byte_rate_state& state,
                                       uint64_t now_ms,
                                       uint64_t stale_ms = kWireRateStaleMs);

}  // namespace molink
