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

hello_version_claim window_claim(double min, double max) {
  hello_version_claim claim;
  claim.has_min = true;
  claim.min = min;
  claim.has_max = true;
  claim.max = max;
  return claim;
}

void test_viewer_window_intersects_host_window() {
  // A viewer able to read both its own layout and ours must not be turned
  // away: it declares 1..2, this host serves 1, and the session runs at 1.
  const hello_version wider = negotiate_hello_claim(window_claim(1.0, 2.0));
  expect(wider.verdict == hello_version_verdict::compatible,
         "a viewer window that spans the host is compatible");
  expect(wider.compatible(), "the session runs");
  expect(wider.effective == kProtocolMax,
         "the session is carried at the highest shared version");

  const hello_version narrower = negotiate_hello_claim(window_claim(1.0, 1.0));
  expect(narrower.verdict == hello_version_verdict::compatible,
         "an exactly matching window is compatible");
  expect(narrower.effective == 1, "the only shared version is used");
}

void test_window_beyond_the_host_is_refused() {
  // A viewer that cannot read this host's layout at all says so up front and
  // is declined before it sends a login token. This is the case the legacy
  // single `protocol` could not express.
  const hello_version newer = negotiate_hello_claim(window_claim(2.0, 3.0));
  expect(newer.verdict == hello_version_verdict::too_new,
         "a window above the host is too new");
  expect(!newer.compatible(), "it is refused");

  // ...and the mirror image, which no shipping host can produce yet: a host
  // that retired layout 1 refuses a viewer that only speaks it.
  const hello_version old_viewer =
      negotiate_hello_claim(window_claim(1.0, 2.0), 3, 4);
  expect(old_viewer.verdict == hello_version_verdict::too_old,
         "a host that retired the layout refuses an old-only viewer");
  expect(!old_viewer.compatible(), "too-old is refused");

  const hello_version spanning = negotiate_hello_claim(window_claim(2.0, 3.0), 1, 2);
  expect(spanning.verdict == hello_version_verdict::compatible,
         "a viewer spanning the host window is accepted at the host maximum");
  expect(spanning.effective == 2, "the effective version is the host maximum");
  expect(spanning.claimed == 2, "the echo reports the carried version");
}

void test_window_open_ended_and_malformed() {
  // Only one bound stated: the other side is open towards the host's range.
  hello_version_claim min_only;
  min_only.has_min = true;
  min_only.min = 1.0;
  const hello_version open_max = negotiate_hello_claim(min_only);
  expect(open_max.verdict == hello_version_verdict::compatible,
         "a minimum-only window is accepted");
  expect(open_max.effective == kProtocolMax,
         "an open maximum runs at the host maximum");

  // Unusable, fractional, zero, inverted or non-finite bounds say nothing
  // usable; they must never lock a working client out.
  const double bad_bounds[] = {0.0, -1.0, 1.5, std::numeric_limits<double>::quiet_NaN(),
                               std::numeric_limits<double>::infinity()};
  for (const double bad : bad_bounds) {
    const hello_version lower = negotiate_hello_claim(window_claim(bad, 9.0));
    expect(lower.verdict == hello_version_verdict::invalid,
           "an unusable minimum is classified invalid");
    expect(lower.compatible(), "an unusable minimum never fails the hello");
    const hello_version upper = negotiate_hello_claim(window_claim(1.0, bad));
    expect(upper.verdict == hello_version_verdict::invalid,
           "an unusable maximum is classified invalid");
    expect(upper.compatible(), "an unusable maximum never fails the hello");
  }
  const hello_version inverted = negotiate_hello_claim(window_claim(3.0, 2.0));
  expect(inverted.verdict == hello_version_verdict::invalid,
         "a window that ends before it starts is invalid");
  expect(inverted.compatible(), "an inverted window never fails the hello");

  // A huge maximum is not a version to cast: the host caps the overlap.
  const hello_version huge_max = negotiate_hello_claim(window_claim(1.0, 1e300));
  expect(huge_max.verdict == hello_version_verdict::compatible,
         "a huge maximum is harmless");
  expect(huge_max.effective == kProtocolMax,
         "the effective version stays inside the host window");
  expect(huge_max.claimed == kProtocolMax, "the echo stays inside the host window");
}

void test_window_wins_over_the_legacy_field() {
  // A viewer that states both shapes is judged by its window: the single
  // field is what it would say to a host that cannot read windows.
  hello_version_claim claim = window_claim(1.0, 1.0);
  claim.has_version = true;
  claim.version = 3.0;
  const hello_version v = negotiate_hello_claim(claim);
  expect(v.verdict == hello_version_verdict::compatible,
         "the window wins over a contradictory single field");
  expect(v.effective == 1, "the session runs at the shared version");
  expect(v.claimed == 1, "the echo describes the window");
}

}  // namespace

int main() {
  test_missing_field_is_legacy_version_one();
  test_current_version_is_compatible();
  test_future_major_is_refused();
  test_unreadable_values_are_ignored();
  test_huge_values_do_not_overflow();
  test_served_window_matches_the_verdict();
  test_viewer_window_intersects_host_window();
  test_window_beyond_the_host_is_refused();
  test_window_open_ended_and_malformed();
  test_window_wins_over_the_legacy_field();
  std::printf("hello_version: %d checks, %d failures\n", checks, failures);
  return failures == 0 ? 0 : 1;
}
