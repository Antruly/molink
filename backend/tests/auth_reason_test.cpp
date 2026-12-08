// The `auth.code reject` log line, the session error's `reason` field and the
// host settings page all name the same four refusals. The classifier is a pure
// header so this test and the host cannot drift on which state maps to which
// reason: a typo is `wrong`, a code that rotation replaced is `expired`, a code
// that ran out of uses is `used`, and a throttled peer is `rate_limited`
// without its code ever being looked at.
//
// The second half drives a real auth_state so the reported reason is also what
// login() actually produces, not only what the pure function would say.
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <string>

#include "auth_reason.h"
#include "auth_state.h"

namespace {

namespace fs = std::filesystem;

int failures = 0;

void expect(bool condition, const char* message) {
  if (condition) return;
  std::fprintf(stderr, "FAIL: %s\n", message);
  ++failures;
}

void expect_reason(const molink::auth_code_attempt& attempt,
                   molink::auth_code_reason reason, const char* message) {
  const molink::auth_code_verdict verdict = molink::classify_auth_code(attempt);
  if (verdict.reason == reason) return;
  std::fprintf(stderr, "FAIL: %s (got %s)\n", message,
               molink::auth_code_reason_name(verdict.reason));
  ++failures;
}

void test_mapping() {
  using namespace molink;

  // A throttled peer never reaches the code comparison, even when the code it
  // would have presented was right.
  auth_code_attempt limited;
  limited.rate_delay = 30;
  limited.long_term_match = true;
  const auth_code_verdict limited_verdict = classify_auth_code(limited);
  expect(!limited_verdict.accepted, "a throttled attempt is refused");
  expect_reason(limited, auth_code_reason::rate_limited,
                "a positive delay maps to rate_limited");
  expect(limited_verdict.remaining == 30,
         "rate_limited carries the seconds still to wait");

  auth_code_attempt banned;
  banned.rate_delay = -1;
  expect_reason(banned, auth_code_reason::rate_limited,
                "a ban maps to rate_limited");
  expect(classify_auth_code(banned).remaining == -1,
         "a ban reports -1 seconds");

  // The long-term code is always valid; it has no use budget.
  auth_code_attempt long_term;
  long_term.long_term_match = true;
  expect(classify_auth_code(long_term).accepted,
         "the long-term code is accepted");
  expect_reason(long_term, auth_code_reason::none,
                "an accepted long-term code has no reason");

  // A wrong value matches nothing.
  auth_code_attempt typo;
  expect_reason(typo, auth_code_reason::wrong, "an unknown value is wrong");
  expect(!classify_auth_code(typo).accepted, "an unknown value is refused");

  // The current temporary code with budget left is accepted.
  auth_code_attempt current;
  current.temp_match = true;
  current.temp_remaining = 3;
  const auth_code_verdict current_verdict = classify_auth_code(current);
  expect(current_verdict.accepted, "the current temporary code is accepted");
  expect(current_verdict.remaining == 3, "an accepted code reports its budget");
  expect_reason(current, auth_code_reason::none,
                "an accepted temporary code has no reason");

  // Matching the current code with no uses left is `used`, not `wrong`.
  auth_code_attempt spent;
  spent.temp_match = true;
  spent.temp_remaining = 0;
  expect_reason(spent, auth_code_reason::used,
                "the current code with an empty budget is used");
  expect(!classify_auth_code(spent).accepted, "an empty budget is refused");

  // A code the host already spent, still present in the viewer.
  auth_code_attempt retired_used;
  retired_used.used_match = true;
  expect_reason(retired_used, auth_code_reason::used,
                "a previously spent code is used");

  // A code that rotation replaced (daily rollover, a new code from settings,
  // or the single-use code refreshing at startup).
  auth_code_attempt rotated;
  rotated.expired_match = true;
  expect_reason(rotated, auth_code_reason::expired,
                "a replaced code is expired");

  // A disabled mode does not validate its old digits.
  auth_code_attempt disabled;
  disabled.temp_enabled = false;
  disabled.temp_match = true;
  disabled.temp_remaining = 5;
  expect_reason(disabled, auth_code_reason::wrong,
                "a code from a disabled mode is not accepted");

  // The names are the wire/log contract.
  expect(std::string(auth_code_reason_name(auth_code_reason::expired)) ==
                 "expired" &&
             std::string(auth_code_reason_name(auth_code_reason::used)) ==
                 "used" &&
             std::string(auth_code_reason_name(auth_code_reason::wrong)) ==
                 "wrong" &&
             std::string(
                 auth_code_reason_name(auth_code_reason::rate_limited)) ==
                 "rate_limited",
         "reason names match the log and wire vocabulary");
}

void set_config_dir(const fs::path& dir) {
#if defined(_WIN32)
  _putenv_s("MOLINK_CONFIG_DIR", dir.string().c_str());
#else
  setenv("MOLINK_CONFIG_DIR", dir.string().c_str(), 1);
#endif
}

fs::path make_temp_dir() {
  const auto stamp =
      std::chrono::steady_clock::now().time_since_epoch().count();
  const fs::path dir = fs::temp_directory_path() /
                       ("molink-auth-reason-" + std::to_string(stamp));
  std::error_code ec;
  fs::remove_all(dir, ec);
  fs::create_directories(dir, ec);
  return dir;
}

/// End to end through auth_state: the reason login() reports must match what
/// happened to the code, so the log line is not just the pure function talking
/// to itself.
void test_auth_state_reports_reason() {
  using namespace molink;
  const fs::path dir = make_temp_dir();
  set_config_dir(dir);

  app_settings seed;
  seed.device_name = "auth-reason-test";
  seed.long_term_code = "Test1234";
  save_settings(seed);

  auth_state auth(load_settings());

  // A single-use temporary code: accepted once, spent afterwards.
  const std::string single = auth.view().value;
  expect(!single.empty(), "the host has a temporary code");
  const login_result first = auth.login(single, std::string(), true);
  expect(first.ok, "the first use of the single-use code is accepted");

  const std::string next = auth.view().value;
  expect(next != single, "spending the code rotates it");

  const login_result replay = auth.login(single, std::string(), true);
  expect(!replay.ok, "the spent code is refused");
  expect(replay.reason == auth_code_reason::used,
         "the spent code reports used");

  const login_result rotated = auth.login("000000", std::string(), true);
  expect(!rotated.ok, "an unknown code is refused");
  expect(rotated.reason == auth_code_reason::wrong,
         "an unknown code reports wrong");
  expect(rotated.remaining >= 1, "a refused attempt still names the budget");

  // Setting a new code retires the old one as replaced, and the new one works.
  std::string err;
  auth.set_temp("multi", 4, "4321", err);
  const login_result expired = auth.login(next, std::string(), true);
  expect(!expired.ok, "the replaced code is refused");
  expect(expired.reason == auth_code_reason::expired,
         "the replaced code reports expired");
  expect(auth.login("4321", std::string(), true).ok,
         "the new code is accepted");

  // A long-term code never reports a refusal reason.
  const login_result long_term = auth.login("Test1234", std::string(), true);
  expect(long_term.ok && long_term.reason == auth_code_reason::none,
         "the long-term code is accepted without a reason");

  std::error_code ec;
  fs::remove_all(dir, ec);
}

}  // namespace

int main() {
  test_mapping();
  test_auth_state_reports_reason();
  if (failures == 0) std::printf("ok: auth reason\n");
  return failures == 0 ? 0 : 1;
}
