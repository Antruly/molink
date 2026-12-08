// The four rejection reasons the host reports for a refused verification code:
// wrong / used / expired / rate_limited. The mapping is a pure header, so this
// test drives it without an auth_state, a clock or a config directory.
#include <cstdio>
#include <string>

#include "auth_code_reason.h"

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

void expect_name(code_reject_reason reason, const char* expected,
                 const char* description) {
  const char* actual = code_reject_reason_name(reason);
  const bool ok = actual != nullptr && std::string(actual) == expected;
  ++checks;
  if (ok) return;
  ++failures;
  std::fprintf(stderr, "FAIL: %s (wanted %s, got %s)\n", description,
               expected, actual != nullptr ? actual : "(null)");
}

void test_wrong() {
  // Nothing matched: an ordinary typo.
  const code_reject reject = classify_code_reject(code_reject_probe{});
  expect(reject.reason == code_reject_reason::wrong,
         "an unmatched code is `wrong`");
  expect_name(reject.reason, "wrong", "`wrong` is the wire/log spelling");

  // A live match with uses left is carried through unchanged, so a caller
  // cannot turn "right code" into a rejection by accident.
  code_reject_probe live;
  live.matches_current = true;
  live.remaining = 3;
  expect(classify_code_reject(live).remaining == 3,
         "the probe carries the live code's remaining count");
}

void test_used() {
  // The code was spent: either it is a retired code filed as spent, or the
  // live code has no uses left.
  code_reject_probe retired;
  retired.matches_retired = true;
  retired.retired_reason = code_reject_reason::used;
  retired.remaining = 0;
  const code_reject used = classify_code_reject(retired);
  expect(used.reason == code_reject_reason::used,
         "a spent retired code reports `used`");
  expect(used.remaining == 0, "the remaining count travels with the reason");
  expect_name(used.reason, "used", "`used` is the wire/log spelling");

  code_reject_probe exhausted;
  exhausted.matches_current = true;
  exhausted.remaining = 0;
  expect(classify_code_reject(exhausted).reason == code_reject_reason::used,
         "a matching code with no uses left is `used`");
}

void test_expired() {
  // The code was replaced by a rotation (new day, fresh code, mode change).
  code_reject_probe retired;
  retired.matches_retired = true;
  retired.retired_reason = code_reject_reason::expired;
  retired.remaining = 2;
  const code_reject expired = classify_code_reject(retired);
  expect(expired.reason == code_reject_reason::expired,
         "a rotated-out code reports `expired`");
  expect(expired.remaining == 2,
         "an expired code still carries the live code's remaining count");
  expect_name(expired.reason, "expired", "`expired` is the wire/log spelling");
}

void test_rate_limited() {
  // Over budget: the throttle wins over the credential reason, because it is
  // what the client has to act on.
  const code_reject wrong{code_reject_reason::wrong, 4};
  const code_reject limited = with_rate_limit(wrong, true);
  expect(limited.reason == code_reject_reason::rate_limited,
         "a throttled address reports `rate_limited`");
  expect(limited.remaining == 4,
         "the code budget is kept alongside the throttle");
  expect_name(limited.reason, "rate_limited",
              "`rate_limited` is the wire/log spelling");

  const code_reject unchanged = with_rate_limit(wrong, false);
  expect(unchanged.reason == code_reject_reason::wrong,
         "an unthrottled address keeps the credential reason");
  expect(unchanged.remaining == 4,
         "an unthrottled address keeps the remaining count");
}

void test_disabled_mode() {
  // The digits match the live code, but the mode is switched off: nothing was
  // spent, so this is `wrong`, not `used`.
  code_reject_probe disabled;
  disabled.matches_current = true;
  disabled.remaining = 5;
  disabled.temp_enabled = false;
  expect(classify_code_reject(disabled).reason == code_reject_reason::wrong,
         "a disabled mode's live code is `wrong`, not `used`");
}

void test_retired_history_wins() {
  // A retired match is more specific than "nothing matched".
  code_reject_probe both;
  both.matches_current = true;
  both.remaining = 0;
  both.matches_retired = true;
  both.retired_reason = code_reject_reason::expired;
  expect(classify_code_reject(both).reason == code_reject_reason::expired,
         "the retired history answers before the current-code guess");

  // A retired code only ever means `used` or `expired`. A stored reason
  // outside that pair (only possible through a bug) must not leak out.
  code_reject_probe odd;
  odd.matches_retired = true;
  odd.retired_reason = code_reject_reason::rate_limited;
  odd.remaining = 6;
  const code_reject odd_reject = classify_code_reject(odd);
  expect(odd_reject.reason == code_reject_reason::used,
         "a malformed retired reason degrades to `used`");
  expect_name(odd_reject.reason, "used",
              "a retired code never reports `rate_limited`");
}

void test_log_line() {
  // The host-log text is a support contract; pin the literal shape so a
  // refactor cannot quietly break the W4 grep.
  const code_reject used{code_reject_reason::used, 0};
  expect(code_reject_message(used) == "reject reason=used remaining=0",
         "the log message names the reason and the remaining count");
  const code_reject expired{code_reject_reason::expired, 4};
  expect(code_reject_message(expired) == "reject reason=expired remaining=4",
         "the remaining count is the live code's budget");
  const code_reject limited =
      with_rate_limit(code_reject{code_reject_reason::wrong, 2}, true);
  expect(code_reject_message(limited) ==
             "reject reason=rate_limited remaining=2",
         "a throttled line says rate_limited and keeps the budget");
}

}  // namespace

int main() {
  test_wrong();
  test_used();
  test_expired();
  test_rate_limited();
  test_disabled_mode();
  test_retired_history_wins();
  test_log_line();
  if (failures == 0) {
    std::printf("ok: auth code reason (%d checks)\n", checks);
  }
  return failures == 0 ? 0 : 1;
}
