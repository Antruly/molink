// GET /api/settings/security: the read-only idle-lock document and the
// credential rule that keeps it off the open routes. The route itself is a
// thin wrapper over these pure helpers, so this test pins both the default
// JSON (the W3 acceptance reads it) and the 401 condition.
#include <cstdio>
#include <string>

#include "security_settings.h"

namespace {

using namespace molink;

int checks = 0;
int failures = 0;

void expect(bool value, const char* description) {
  ++checks;
  if (value) return;
  ++failures;
  std::fprintf(stderr, "FAIL: %s\n", description);
}

void expect_json(const security_settings_view& view, const std::string& want,
                 const char* description) {
  const std::string got = security_settings_to_json(view);
  ++checks;
  if (got == want) return;
  ++failures;
  std::fprintf(stderr, "FAIL: %s\n  want %s\n  got  %s\n", description,
               want.c_str(), got.c_str());
}

void test_default() {
  // The compiled default: 60 s, lock on, nothing user-set.
  const security_settings_view view = security_settings_from(60, false);
  expect(view.idle_lock_seconds == 60, "the default idle lock is 60 s");
  expect(view.lock_on_idle, "60 s means the lock is on");
  expect(!view.user_configured, "the default is not user-configured");
  expect_json(view,
              "{\"idle_lock_seconds\":60,\"lock_on_idle\":true,"
              "\"source\":\"default\"}",
              "the default document is stable");
}

void test_disabled() {
  // 0 disables the lock; the document derives the boolean instead of asking
  // the caller to remember the convention.
  const security_settings_view view = security_settings_from(0, true);
  expect(view.idle_lock_seconds == 0, "0 is preserved");
  expect(!view.lock_on_idle, "0 means the lock is off");
  expect_json(view,
              "{\"idle_lock_seconds\":0,\"lock_on_idle\":false,"
              "\"source\":\"user\"}",
              "a user-set disabled lock reports source=user");

  // A negative value cannot disable further; it clamps to 0 rather than
  // reporting a nonsense countdown.
  expect(!security_settings_from(-5, false).lock_on_idle,
         "a negative value clamps to disabled");
}

void test_user_source() {
  const security_settings_view view = security_settings_from(300, true);
  expect_json(view,
              "{\"idle_lock_seconds\":300,\"lock_on_idle\":true,"
              "\"source\":\"user\"}",
              "a persisted timeout reports source=user");
}

void test_no_token_is_refused() {
  // No Authorization header at all: the route answers 401, it is not an open
  // health-style probe.
  expect(!security_settings_read_authorized("", false, "client-token"),
         "a missing token is refused");
  expect(!security_settings_read_authorized("", true, "client-token"),
         "even a valid session is not inferred from an empty token");
}

void test_tokens() {
  // The shell's per-launch client token, which is what
  // ~/.config/molink/client_token holds, is accepted.
  expect(security_settings_read_authorized("client-token", false,
                                           "client-token"),
         "the client token is accepted");
  // A session token (from /api/login) is accepted too.
  expect(security_settings_read_authorized("session-token", true,
                                           "client-token"),
         "a session token is accepted");
  // Anything else is refused.
  expect(!security_settings_read_authorized("wrong", false, "client-token"),
         "a non-matching token is refused");
  // A missing server-side token must not match every request.
  expect(!security_settings_read_authorized("anything", false, ""),
         "an unset client token does not match");
}

}  // namespace

int main() {
  test_default();
  test_disabled();
  test_user_source();
  test_no_token_is_refused();
  test_tokens();
  if (failures == 0) {
    std::printf("ok: security settings (%d checks)\n", checks);
  }
  return failures == 0 ? 0 : 1;
}
