#include "transport/dataplane.h"

namespace molink {
namespace dataplane {

bool is_quic_protocol(const std::string& protocol) {
  // "http3" is WebSocket over HTTP/3 (RFC 9220); "quic" is a native MOLK
  // stream on a QUIC connection. Both are QUIC on the wire, which is what the
  // data plane cares about. A plain "udp" relay is a different protocol with
  // no retransmission and must not be counted as QUIC.
  return protocol == "quic" || protocol == "http3";
}

std::string carrier_label(const std::string& protocol,
                          const std::string& path) {
  std::string base = protocol;
  if (protocol == "websocket") {
    base = "ws";
  } else if (protocol.empty()) {
    base = "unknown";
  }
  // "direct" is the default and adds nothing; a relay or P2P path is the
  // interesting part and has to be visible next to the protocol, so a
  // "quic-relay" session can never be mistaken for a direct one in a log.
  if (path.empty() || path == "direct") return base;
  return base + "-" + path;
}

decision choose(const carrier& active, const host_availability& host) {
  decision result;
  result.label = carrier_label(active.protocol, active.path);

  if (!active.open) {
    // A transport that reports QUIC as its protocol but is already closed
    // never carried anything. The session will be closed by the controller;
    // reporting it as a QUIC carrier would be a lie in the log.
    result.reason = "carrier-closed";
    return result;
  }
  if (is_quic_protocol(active.protocol)) {
    result.carrier_kind = kind::quic;
    return result;
  }
  // The active carrier is not QUIC. Name the most useful reason: a relay
  // session settled on a non-QUIC endpoint of the directory's ladder, which
  // this host's own listeners have nothing to do with; a direct session was
  // offered QUIC but the peer chose a different door; or this host has no
  // QUIC door at all.
  if (active.path == "relay") {
    result.reason = "relay-fallback";
  } else if (host.quic || host.http3) {
    result.reason = "peer-not-quic";
  } else {
    result.reason = "quic-unavailable";
  }
  return result;
}

const char* reason_text(const std::string& reason) {
  if (reason == "carrier-closed") {
    return "the transport was already closed before the session started";
  }
  if (reason == "relay-fallback") {
    return "the relay ladder settled on a non-QUIC endpoint";
  }
  if (reason == "peer-not-quic") {
    return "QUIC is served but the peer connected over another protocol";
  }
  if (reason == "quic-unavailable") {
    return "no QUIC listener is available on this host";
  }
  return "the session does not use QUIC";
}

}  // namespace dataplane
}  // namespace molink
