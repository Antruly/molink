#pragma once

#include <cstdint>
#include <string>

namespace molink {

/// Where the time before a relayed session starts goes. Filled by
/// p2p_manager on the incoming path: the directory call, the relay pairing
/// (QUIC handshake plus `relay-ready`), and the sum from the session signal
/// to pairing. Kept a plain struct with a pure formatter so the log line the
/// reconnect budget is read from can be tested without networking.
struct relay_timing {
  /// `relay_create` round-trip to the directory.
  uint64_t create_ms = 0;
  /// Relay transport start to `relay-ready`.
  uint64_t pair_ms = 0;
  /// Session signal to `relay-ready`.
  uint64_t total_ms = 0;
};

/// One line per incoming relay attempt, e.g.
/// `relay timing abc123: create=12 ms pair=210 ms total=227 ms`.
/// A zero stays `0`; callers pass the already-clamped deltas.
inline std::string relay_timing_line(const std::string& connect_id,
                                     const relay_timing& timing) {
  return "relay timing " + connect_id + ": create=" +
         std::to_string(timing.create_ms) + " ms pair=" +
         std::to_string(timing.pair_ms) + " ms total=" +
         std::to_string(timing.total_ms) + " ms";
}

}  // namespace molink
