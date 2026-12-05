#pragma once

#include <string>

namespace molink {
namespace dataplane {

/// The carrier the session's control and file bytes actually used.
enum class kind {
  /// The session runs on QUIC (HTTP/3 or a native QUIC stream).
  quic,
  /// Anything else: WebSocket, HTTP/2 WebSocket, TCP or plain UDP.
  fallback,
};

/// What the session transport reports about itself. `protocol` is
/// `session_transport::data_carrier()` (usually `name()`), `path` is
/// `data_carrier_path()`; `open` is `is_open()` at the moment the session
/// starts.
struct carrier {
  std::string protocol;
  std::string path;
  bool open = false;
};

/// The host's QUIC doors: whether the native QUIC session listener and the
/// HTTP/3 WebSocket listener actually came up on this host. The welcome reads
/// the same two atomics.
struct host_availability {
  bool quic = false;
  bool http3 = false;
};

struct decision {
  kind carrier_kind = kind::fallback;
  /// Short label for logs: "quic-relay", "http3", "ws", "ws-relay", ...
  std::string label;
  /// Why QUIC was not used. Empty when `carrier_kind == kind::quic`.
  std::string reason;
};

/// True when @p protocol travels over QUIC. Native QUIC streams and
/// WebSocket-on-HTTP/3 both count; anything else does not.
bool is_quic_protocol(const std::string& protocol);

/// Builds the log label for a carrier. A direct carrier uses the short name
/// ("ws" for websocket, "http3" for HTTP/3); a relay or P2P carrier appends
/// its path ("quic-relay", "ws-relay", "udp-p2p"). An unknown protocol keeps
/// its own name.
std::string carrier_label(const std::string& protocol, const std::string& path);

/// Decides whether control and file traffic are on QUIC and, when they are
/// not, why. Pure: no sockets, no clock, no logging, so the fallback decision
/// is testable without a network.
///
/// `active` may describe a closed transport. An open QUIC carrier always wins;
/// a closed one is a fallback with reason `carrier-closed` even though its
/// protocol name says QUIC.
decision choose(const carrier& active, const host_availability& host);

/// Human-readable text for a decision's reason, used in the fallback log line.
const char* reason_text(const std::string& reason);

}  // namespace dataplane
}  // namespace molink
