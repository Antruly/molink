// Host-name questions asked of the OS: the numeric literal a relay endpoint
// needs, and the local source address a route picks.
//
// These used to be two `#if defined(_WIN32)` / `#else` copies inside
// server_client.cpp. Both are exercised here on every CI host: literals never
// touch DNS, and loopback always has a route, so no case depends on the
// machine's network layout.
#include <cstdio>
#include <string>

#include "platform/host_address.h"

namespace {

int checks = 0;
int failures = 0;

void expect(bool value, const char* description) {
  ++checks;
  if (value) return;
  ++failures;
  std::fprintf(stderr, "FAIL: %s\n", description);
}

void expect_text(const std::string& actual, const std::string& wanted,
                 const char* description) {
  ++checks;
  if (actual == wanted) return;
  ++failures;
  std::fprintf(stderr, "FAIL: %s (got \"%s\", wanted \"%s\")\n", description,
               actual.c_str(), wanted.c_str());
}

void test_resolve_numeric_host() {
  using molink::platform::resolve_numeric_host;
  std::string out;
  expect(resolve_numeric_host("127.0.0.1", out), "an IPv4 literal resolves");
  expect_text(out, "127.0.0.1", "the IPv4 literal comes back unchanged");
  expect(resolve_numeric_host("::1", out), "an IPv6 literal resolves");
  expect_text(out, "::1", "the IPv6 literal comes back unchanged");
  out = "stale";
  expect(!resolve_numeric_host("", out), "an empty name does not resolve");
  expect_text(out, "", "a failed resolve clears the output");
  expect(!resolve_numeric_host("[::1]", out),
         "a bracketed literal is not a name");
}

void test_route_local_address() {
  using molink::platform::route_local_address;
  // Loopback has a route on every host, so the answer is exactly the address
  // that was dialled - no interface walking, no VPN or docker adapter.
  expect_text(route_local_address("127.0.0.1", 9), "127.0.0.1",
              "the route to IPv4 loopback starts at 127.0.0.1");
  expect_text(route_local_address("::1", 9), "::1",
              "the route to IPv6 loopback starts at ::1");
  expect_text(route_local_address("", 9), "",
              "an empty name has no route");
  expect_text(route_local_address("this name has spaces", 9), "",
              "an unparseable name has no route");
}

}  // namespace

int main() {
  test_resolve_numeric_host();
  test_route_local_address();
  std::printf("platform_host_address: %d checks, %d failures\n", checks,
              failures);
  return failures == 0 ? 0 : 1;
}
