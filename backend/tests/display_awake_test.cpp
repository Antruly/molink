// Display-awake bookkeeping tests. No framework: this is the executable
// specification for the platform entry point the capture pipeline now calls
// instead of carrying its own #ifdef. The OS assertion itself cannot be
// asserted from a unit test, so what is pinned down here is the contract the
// callers rely on: the recorded state follows the last request, repeated
// requests are safe, and a detach always ends with the state cleared.
#include <cstdio>
#include <string>

#include "platform/display_awake.h"

namespace {

int g_failures = 0;
int g_checks = 0;

void expect(bool ok, const std::string& what) {
  ++g_checks;
  if (!ok) {
    ++g_failures;
    std::fprintf(stderr, "FAIL: %s\n", what.c_str());
  }
}

}  // namespace

int main() {
  using molink::platform::display_awake_requested;
  using molink::platform::keep_display_awake;

  expect(!display_awake_requested(), "idle process has not requested awake");

  // A viewer attach: the request is recorded.
  keep_display_awake(true);
  expect(display_awake_requested(), "attach requests awake");

  // A second attach (the viewer re-sends its stream request) must not look
  // like a detach or flip the state.
  keep_display_awake(true);
  expect(display_awake_requested(), "repeated attach stays awake");

  // A detach clears the request.
  keep_display_awake(false);
  expect(!display_awake_requested(), "detach clears the request");

  // A second detach is harmless: the capture loop can stop twice when a
  // session is torn down from the controller and from the source.
  keep_display_awake(false);
  expect(!display_awake_requested(), "repeated detach stays cleared");

  // Attach again to prove the state is not latched after a detach.
  keep_display_awake(true);
  expect(display_awake_requested(), "re-attach after detach requests awake");
  keep_display_awake(false);
  expect(!display_awake_requested(), "final detach clears the request");

  std::fprintf(stderr, "display_awake: %d checks, %d failures\n", g_checks,
               g_failures);
  return g_failures == 0 ? 0 : 1;
}
