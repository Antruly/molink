// Who owns the optional privilege helper, and what the core is allowed to do
// with it. The rule is pure so both answers are asserted on every host: the
// Windows build must start and stop the helper, the Linux and macOS builds
// must leave the unit alone and keep the caller's error string untouched.
#include <cstdio>
#include <string>

#include "platform/session_helper.h"

namespace {

int checks = 0;
int failures = 0;

using molink::platform::owns_session_helper;
using molink::platform::release_session_helper;
using molink::platform::session_helper_action;
using molink::platform::session_helper_step;
using molink::platform::sync_session_helper;

void expect(bool value, const char* description) {
  ++checks;
  if (value) return;
  ++failures;
  std::fprintf(stderr, "FAIL: %s\n", description);
}

}  // namespace

int main() {
  // The decision itself: a platform that owns no helper never acts, whatever
  // the setting says; an owner follows the setting.
  expect(session_helper_step(false, true) == session_helper_action::none,
         "a non-owning platform never starts a helper");
  expect(session_helper_step(false, false) == session_helper_action::none,
         "a non-owning platform never stops a helper");
  expect(session_helper_step(true, true) == session_helper_action::start,
         "an owning platform starts when the setting is on");
  expect(session_helper_step(true, false) == session_helper_action::stop,
         "an owning platform stops when the setting is off");

  // Compiled answers for this host. Windows owns the LocalSystem helper;
  // Linux hands the desktop shell to systemd --user and macOS has no helper.
#if defined(_WIN32)
  expect(owns_session_helper(), "windows owns the session helper");
#else
  expect(!owns_session_helper(),
         "this platform does not own a session helper");
#endif

  // Only the no-op paths run here: on Windows these calls would really start
  // or stop a service, which a unit test must not do to the machine it runs
  // on. A no-op must not invent an error either.
  if (!owns_session_helper()) {
    std::string error = "sentinel";
    sync_session_helper(true, &error);
    expect(error == "sentinel",
           "a non-owning platform leaves the error string untouched");
    sync_session_helper(false, nullptr);
    release_session_helper(nullptr);
    release_session_helper(&error);
    expect(error == "sentinel",
           "releasing a helper on a non-owning platform reports nothing");
  }

  std::printf("%d checks, %d failures\n", checks, failures);
  return failures == 0 ? 0 : 1;
}
