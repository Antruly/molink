// The data-plane decision: control and file bytes are on QUIC when the
// session's carrier is QUIC; otherwise the log names the fallback and why.
// Pure functions, so the fallback cases are checked without a network.

#include <cstdio>
#include <string>

#include "transport/dataplane.h"

namespace {

int g_checks = 0;
int g_failures = 0;

void expect(bool condition, const char* what) {
  ++g_checks;
  if (!condition) {
    ++g_failures;
    std::printf("FAIL: %s\n", what);
  }
}

void expect_eq(const std::string& actual, const std::string& wanted,
               const char* what) {
  ++g_checks;
  if (actual != wanted) {
    ++g_failures;
    std::printf("FAIL: %s (got \"%s\", wanted \"%s\")\n", what,
                actual.c_str(), wanted.c_str());
  }
}

using namespace molink::dataplane;

}  // namespace

int main() {
  // Native QUIC and WebSocket-over-HTTP/3 are both QUIC carriers.
  expect(is_quic_protocol("quic"), "native quic counts as QUIC");
  expect(is_quic_protocol("http3"), "http3 counts as QUIC");
  expect(!is_quic_protocol("websocket"), "websocket is not QUIC");
  expect(!is_quic_protocol("http2"), "http2 is not QUIC");
  expect(!is_quic_protocol("udp"), "plain udp relay is not QUIC");
  expect(!is_quic_protocol(""), "empty protocol is not QUIC");

  // Labels are what the log prints. The exact spelling the task asks for is
  // `session transport=quic-relay`.
  expect_eq(carrier_label("quic", "relay"), "quic-relay",
            "quic relay label");
  expect_eq(carrier_label("websocket", "relay"), "ws-relay",
            "websocket relay label");
  expect_eq(carrier_label("websocket", "direct"), "ws", "direct ws label");
  expect_eq(carrier_label("websocket", ""), "ws", "pathless ws label");
  expect_eq(carrier_label("http3", "direct"), "http3", "direct h3 label");
  expect_eq(carrier_label("quic", "direct"), "quic", "direct quic label");
  expect_eq(carrier_label("http2", "direct"), "http2", "direct h2 label");
  expect_eq(carrier_label("", "direct"), "unknown", "empty protocol label");
  expect_eq(carrier_label("myproto", "p2p"), "myproto-p2p",
            "unknown protocol keeps its name and path");

  // Direct QUIC: no fallback reason.
  {
    const decision d =
        choose({"quic", "direct", true}, {true, true});
    expect(d.carrier_kind == kind::quic, "direct quic is a QUIC carrier");
    expect(d.reason.empty(), "direct quic has no fallback reason");
    expect_eq(d.label, "quic", "direct quic label");
  }
  // Relay QUIC: the label carries the path so a relay session is never
  // mistaken for a direct one.
  {
    const decision d =
        choose({"quic", "relay", true}, {false, false});
    expect(d.carrier_kind == kind::quic, "relay quic is a QUIC carrier");
    expect(d.reason.empty(), "relay quic has no fallback reason");
    expect_eq(d.label, "quic-relay", "relay quic label");
  }
  // HTTP/3 direct, even when the native QUIC listener is down: one QUIC door
  // is enough.
  {
    const decision d =
        choose({"http3", "direct", true}, {false, true});
    expect(d.carrier_kind == kind::quic, "http3 is a QUIC carrier");
    expect(d.reason.empty(), "http3 has no fallback reason");
  }
  // The core fallback case: no QUIC door on this host, session came in over
  // WebSocket. The decision must be a fallback and name the reason.
  {
    const decision d =
        choose({"websocket", "direct", true}, {false, false});
    expect(d.carrier_kind == kind::fallback, "ws without quic is a fallback");
    expect_eq(d.reason, "quic-unavailable",
              "no listener is the quic-unavailable reason");
    expect_eq(d.label, "ws", "fallback label names the real carrier");
  }
  // QUIC is served, but this peer chose another door.
  {
    const decision d = choose({"websocket", "direct", true}, {true, false});
    expect(d.carrier_kind == kind::fallback, "peer choice is a fallback");
    expect_eq(d.reason, "peer-not-quic", "peer choice reason");
  }
  {
    const decision d = choose({"http2", "direct", true}, {false, true});
    expect_eq(d.reason, "peer-not-quic",
              "an http3 listener is enough for peer-not-quic");
  }
  // Relay sessions settle on the directory's ladder; this host's own
  // listeners say nothing about that choice.
  {
    const decision d = choose({"websocket", "relay", true}, {true, true});
    expect(d.carrier_kind == kind::fallback, "ws relay is a fallback");
    expect_eq(d.reason, "relay-fallback", "relay fallback reason");
    expect_eq(d.label, "ws-relay", "relay fallback label");
  }
  // A carrier that is already closed never carried anything, even if its
  // protocol name says QUIC. Reporting it as QUIC would be a lie in the log.
  {
    const decision d = choose({"quic", "relay", false}, {true, true});
    expect(d.carrier_kind == kind::fallback, "closed quic is a fallback");
    expect_eq(d.reason, "carrier-closed", "closed carrier reason");
    expect_eq(d.label, "quic-relay", "closed carrier keeps its label");
  }
  // Every reason has prose for the console line.
  expect(reason_text("quic-unavailable")[0] != '\0',
         "quic-unavailable has prose");
  expect(reason_text("peer-not-quic")[0] != '\0', "peer-not-quic has prose");
  expect(reason_text("relay-fallback")[0] != '\0',
         "relay-fallback has prose");
  expect(reason_text("carrier-closed")[0] != '\0',
         "carrier-closed has prose");
  expect(reason_text("something-else")[0] != '\0',
         "unknown reason still has prose");

  std::printf("dataplane: %d checks, %d failures\n", g_checks, g_failures);
  return g_failures == 0 ? 0 : 1;
}
