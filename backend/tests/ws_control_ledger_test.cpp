#include "transport/ws_control_ledger.h"

#include <cstdio>
#include <cstdlib>

namespace {

int g_checks = 0;
int g_failures = 0;

void expect(bool ok, const char* what) {
  ++g_checks;
  if (!ok) {
    ++g_failures;
    std::printf("FAIL: %s\n", what);
  }
}

}  // namespace

int main() {
  using molink::ws_control_ledger;
  using molink::ws_unmasked_frame_bytes;

  // Frame-size arithmetic: 2-byte base header, 2-byte extended length up to
  // 64 KiB, 8-byte above it. h2/h3 websocket frames are unmasked.
  expect(ws_unmasked_frame_bytes(0) == 2, "an empty frame is just its header");
  expect(ws_unmasked_frame_bytes(125) == 127,
         "a short frame has a 2-byte header");
  expect(ws_unmasked_frame_bytes(126) == 130,
         "a 126-byte payload takes the 2-byte extended length");
  expect(ws_unmasked_frame_bytes(65535) == 65539,
         "the 2-byte extended length covers up to 65535 payload bytes");
  expect(ws_unmasked_frame_bytes(65536) == 65546,
         "a 65536-byte payload takes the 8-byte extended length");

  {
    ws_control_ledger ledger;
    ledger.record(ws_unmasked_frame_bytes(15), 15);
    expect(ledger.control_backlog(17) == 15,
           "a queued control message is reported while it is pending");
    expect(ledger.control_backlog(0) == 0,
           "an empty pending queue reports no control backlog");
    expect(ledger.control_backlog(17) == 0,
           "a drained queue forgets the messages that left it");
  }

  {
    ws_control_ledger ledger;
    ledger.record(10, 8);
    ledger.record(100, 0);
    ledger.record(15, 13);
    expect(ledger.control_backlog(130) == 21,
           "all pending control messages are summed while the queue holds them");
    expect(ledger.control_backlog(115) == 13,
           "a fully sent leading frame drops out of the control backlog");
    expect(ledger.control_backlog(15) == 13,
           "only the newest control message remains when the queue drains to it");
    expect(ledger.control_backlog(100) == 13,
           "a partially sent leading frame stays counted");
  }

  {
    ws_control_ledger ledger;
    ledger.record(20, 12);
    expect(ledger.control_backlog(5) == 12,
           "a frame half way out still counts its control payload");
  }

  {
    ws_control_ledger ledger;
    ledger.record(0, 5);
    expect(ledger.control_backlog(1) == 0,
           "a zero-length frame is not recorded");
  }

  {
    ws_control_ledger ledger;
    ledger.record(100, 0);
    ledger.record(10, 8);
    ledger.record(30, 0);
    // A connection that reports more pending bytes than anything recorded
    // (e.g. frames sent before bookkeeping started) keeps the recorded tail.
    expect(ledger.control_backlog(500) == 8,
           "pending bytes beyond the recorded frames keep the recorded control tail");
  }

  {
    ws_control_ledger ledger;
    for (int i = 0; i < 5000; ++i) ledger.record(10, 1);
    expect(ledger.control_backlog(5000 * 10) == 4096,
           "the ledger is capped at 4096 entries and keeps the newest ones");
    ledger.record(10, 1);
    expect(ledger.control_backlog(4096 * 10) == 4096,
           "recording past the cap keeps the total wire count in bounds");
  }

  std::printf("ws control ledger: %s (%d checks, %d failures)\n",
              g_failures == 0 ? "PASS" : "FAIL", g_checks, g_failures);
  return g_failures == 0 ? 0 : 1;
}
