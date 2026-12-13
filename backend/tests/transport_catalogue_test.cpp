// Transport catalogue: what /api/transports is allowed to promise.
//
// The WebTransport entry has two halves -- the h3 endpoint is listening, and
// this build advertises WebTransport in its HTTP/3 SETTINGS. Only the pair
// makes a browser handshake work; the listener alone is what made a page fail
// on `ready` with ERR_METHOD_NOT_SUPPORTED while the host logged nothing at
// all. These checks pin that mapping so the entry cannot drift back to a single
// boolean.
#include <cstdio>
#include <cstring>

#include "transport/transport_catalogue.h"

namespace {

int g_checks = 0;
int g_failures = 0;

void expect(bool ok, const char* what) {
  ++g_checks;
  if (!ok) {
    ++g_failures;
    std::fprintf(stderr, "FAIL: %s\n", what);
  }
}

using molink::transport_catalogue::webtransport_available;
using molink::transport_catalogue::webtransport_note;
using molink::transport_catalogue::webtransport_state;

void test_availability_needs_both_halves() {
  expect(webtransport_available(webtransport_state::listening_with_settings),
         "a listening endpoint on a build that advertises SETTINGS is available");
  expect(!webtransport_available(webtransport_state::listening_without_settings),
         "a listener without the SETTINGS advertisement is not available");
  expect(!webtransport_available(webtransport_state::not_listening),
         "a closed endpoint is not available");
}

void test_notes_name_the_missing_half() {
  const char* ok = webtransport_note(webtransport_state::listening_with_settings);
  const char* half =
      webtransport_note(webtransport_state::listening_without_settings);
  const char* down = webtransport_note(webtransport_state::not_listening);

  expect(ok && std::strlen(ok) > 0, "the available state has a note");
  expect(half && std::strstr(half, "SETTINGS") != nullptr,
         "the half-built note names HTTP/3 SETTINGS");
  expect(half && std::strstr(half, "browsers") != nullptr,
         "the half-built note says who is affected (browsers)");
  expect(down && std::strstr(down, "not listening") != nullptr,
         "the closed state says the endpoint is not listening");

  // Three different states must read differently: a note that fits any state
  // would leave a monitor unable to tell them apart from the response.
  expect(std::strcmp(ok, half) != 0 && std::strcmp(half, down) != 0 &&
             std::strcmp(ok, down) != 0,
         "each state has its own note");
}

}  // namespace

int main() {
  test_availability_needs_both_halves();
  test_notes_name_the_missing_half();
  if (g_failures == 0) {
    std::printf("transport_catalogue: %d checks passed\n", g_checks);
    return 0;
  }
  std::fprintf(stderr, "transport_catalogue: %d/%d checks failed\n", g_failures,
               g_checks);
  return 1;
}
