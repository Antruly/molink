// The native shell's proxy query: the relay fallback only works when the
// `relay=only` flag actually reaches /ws/connect, so the exact query string is
// pinned here instead of being rebuilt inline in the socket code.
#include <cstdio>
#include <string>

#include "session_path.h"

namespace {

int failures = 0;
int checks = 0;

using molink::net::session_connect_path;
using molink::net::session_direct_proxy_path;

void expect(const std::string& actual, const std::string& wanted,
            const char* description) {
  ++checks;
  if (actual == wanted) return;
  ++failures;
  std::fprintf(stderr, "FAIL: %s\n  want: %s\n  got:  %s\n", description,
               wanted.c_str(), actual.c_str());
}

void test_connect_path() {
  expect(session_connect_path("abc123", "", false),
         "/ws/connect?target=abc123",
         "a plain proxy session names only the target");
  expect(session_connect_path("abc123", "", true),
         "/ws/connect?target=abc123&relay=only",
         "the relay fallback appends relay=only");
  expect(session_connect_path("abc123", "tok", true),
         "/ws/connect?target=abc123&client=tok&relay=only",
         "the client token comes before the relay flag");
  expect(session_connect_path("abc123", "tok", false),
         "/ws/connect?target=abc123&client=tok",
         "no relay flag unless asked");
}

void test_direct_path() {
  expect(session_direct_proxy_path("192.168.2.112", 28418, ""),
         "/ws/direct?host=192.168.2.112&port=28418",
         "a direct proxy session carries host and port");
  expect(session_direct_proxy_path("192.168.2.112", 28418, "tok"),
         "/ws/direct?host=192.168.2.112&port=28418&client=tok",
         "the direct path still carries the client token");
}

}  // namespace

int main() {
  test_connect_path();
  test_direct_path();
  std::printf("%d checks, %d failures\n", checks, failures);
  return failures == 0 ? 0 : 1;
}
