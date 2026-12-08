// The console hang-up guard both hosts share.
//
// POSIX is fully exercisable in process: after installing the guard, raising
// SIGHUP must reach the callback with the console-close event, the hang-up
// signal number and keep_running set, and a null callback must be refused
// rather than installing a handler that has nothing to call.
//
// Windows raises console control events from the OS and they cannot be
// synthesized in-process (GenerateConsoleCtrlEvent only works on a process
// group, and Ctrl-Close kills the target). The Windows half is compiled by the
// windows-core job and installed for real by main(), so this test only checks
// the null refusal there and exits 77, which CTest records as skipped.
#include <cstdio>
#include <cstdlib>
#include <cstring>

#include "platform/console_exit.h"

#if !defined(_WIN32)
#include <csignal>
#endif

namespace {

int checks = 0;
int failures = 0;

void expect(bool value, const char* description) {
  ++checks;
  if (value) return;
  ++failures;
  std::fprintf(stderr, "FAIL: %s\n", description);
}

#if !defined(_WIN32)

struct recorded {
  int calls = 0;
  const char* reason = "";
  int code = 0;
  bool keep_running = false;
};

recorded g_first;
recorded g_second;

void record_first(const molink::platform::console_exit_event& event) {
  ++g_first.calls;
  g_first.reason = event.reason;
  g_first.code = event.code;
  g_first.keep_running = event.keep_running;
}

void record_second(const molink::platform::console_exit_event& event) {
  ++g_second.calls;
  g_second.reason = event.reason;
}

#endif

}  // namespace

int main() {
  using molink::platform::install_console_exit_guard;

  expect(!install_console_exit_guard(nullptr),
         "a null callback is refused instead of installed");

#if defined(_WIN32)
  std::printf("platform_console_exit: %d checks, %d failures\n", checks,
              failures);
  std::printf("console control events cannot be synthesized in-process; the "
              "Windows guard is compiled and installed by main()\n");
  return failures == 0 ? 77 : failures;
#else
  expect(install_console_exit_guard(record_first),
         "the SIGHUP guard installs");
  std::raise(SIGHUP);
  expect(g_first.calls == 1, "the guard runs once per hang-up");
  expect(std::strcmp(g_first.reason, "console-close") == 0,
         "the event names the vanished console");
  expect(g_first.code == SIGHUP, "the event carries the hang-up signal");
  expect(g_first.keep_running, "the core is expected to stop on its own");

  // Installing again replaces the handler rather than stacking two.
  expect(install_console_exit_guard(record_second),
         "a second install replaces the first guard");
  std::raise(SIGHUP);
  expect(g_second.calls == 1, "the replacement guard is the one that runs");
  expect(g_first.calls == 1, "the replaced guard is not called again");

  std::printf("platform_console_exit: %d checks, %d failures\n", checks,
              failures);
  return failures == 0 ? 0 : 1;
#endif
}
