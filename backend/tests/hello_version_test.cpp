// hello.protocol negotiation, without a socket or a JSON parser.
#include <cmath>
#include <cstdio>
#include <limits>

#include "protocol/hello_version.h"

namespace {

using namespace molink::protocol;

int checks = 0;
int failures = 0;

void expect(bool value, const char* description) {
  ++checks;
  if (value) return;
  ++failures;
  std::fprintf(stderr, "FAIL: %s\n", description);
}

void test_missing_field_is_legacy_version_one() {
  const hello_version v = negotiate_hello_version(false, 0.0);
  expect(v.verdict == hello_version_verdict::absent,
         "no protocol key is reported as absent");
  expect(v.compatible(), "a pre-field client is accepted");
  expect(v.claimed == 0, "a pre-field client claims nothing");
  expect(v.effective == kProtocolVersion,
         "a pre-field client is treated as the current version");
}

void test_current_version_is_compatible() {
  const hello_version v = negotiate_hello_version(true, 1.0);
  expect(v.verdict == hello_version_verdict::compatible,
         "protocol 1 is compatible");
  expect(v.compatible(), "protocol 1 is accepted");
  expect(v.claimed == 1, "protocol 1 is echoed");
}

void test_future_major_is_refused() {
  for (const double version : {2.0, 3.0, 999.0}) {
    const hello_version v = negotiate_hello_version(true, version);
    expect(v.verdict == hello_version_verdict::too_new,
           "a newer major version is refused");
    expect(!v.compatible(), "a newer major version does not authenticate");
    expect(v.claimed == static_cast<int>(version),
           "the refused version is reported back");
  }
}

void test_unreadable_values_are_ignored() {
  // Zero, negative, fractional and NaN are JSON numbers that must not decide
  // the fate of an otherwise valid hello: they are ignored, not refused.
  const double values[] = {0.0, -1.0, 1.5, 0.5, -2.25,
                           std::numeric_limits<double>::quiet_NaN()};
  for (const double value : values) {
    const hello_version v = negotiate_hello_version(true, value);
    expect(v.verdict == hello_version_verdict::invalid,
           "an unusable protocol value is classified as invalid");
    expect(v.compatible(), "an unusable protocol value never fails the hello");
    expect(v.claimed == 0, "an unreadable value is not echoed as a version");
    expect(v.effective == kProtocolVersion,
           "an unreadable value is treated as the current version");
  }
}

void test_huge_values_do_not_overflow() {
  // 1e300 cannot be cast to int, and infinity is not a version at all; both
  // must be classified without undefined behaviour.
  const hello_version huge = negotiate_hello_version(true, 1e300);
  expect(huge.verdict == hello_version_verdict::too_new,
         "1e300 is a newer major, not an int cast");
  expect(huge.claimed == 0, "an out-of-range value claims nothing");

  const hello_version infinite = negotiate_hello_version(
      true, std::numeric_limits<double>::infinity());
  expect(infinite.verdict == hello_version_verdict::invalid,
         "infinity is unreadable, not version 1000+");
  expect(infinite.compatible(), "infinity does not fail the hello");
}

void test_served_window_matches_the_verdict() {
  // What hello_required advertises must be exactly what the hello gate
  // accepts: a viewer that checks the window before sending its token must
  // not then be refused, and a viewer outside it must not be let through.
  expect(protocol_version_served(1), "the current version is inside the window");
  expect(protocol_version_served(kProtocolMax),
         "the newest version is inside the window");
  expect(!protocol_version_served(kProtocolMax + 1),
         "a newer major is outside the window");
  expect(!protocol_version_served(kProtocolMin - 1),
         "a retired version is outside the window");
  for (int v = 1; v <= 4; ++v) {
    const hello_version n = negotiate_hello_version(true,
                                                    static_cast<double>(v));
    expect(protocol_version_served(v) == n.compatible(),
           "the advertised window and the hello verdict agree");
  }
}

}  // namespace

int main() {
  test_missing_field_is_legacy_version_one();
  test_current_version_is_compatible();
  test_future_major_is_refused();
  test_unreadable_values_are_ignored();
  test_huge_values_do_not_overflow();
  test_served_window_matches_the_verdict();
  std::printf("hello_version: %d checks, %d failures\n", checks, failures);
  return failures == 0 ? 0 : 1;
}
