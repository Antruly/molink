// The directory transport's keep-alive policy, address-family fallback and
// preemptive-reconnect budget, driven as pure decisions.
//
// The symptom this guards against: the heartbeat (one request every 30 s)
// retired its cached connection on every pass because the reuse limit was 4 s.
// Each retirement paid a fresh TLS handshake and, because the resolver returns
// IPv6 first against an IPv4-only directory, a refused IPv6 dial too. The
// server saw a `TLS handshake timed out` for each abandoned half-open socket.
//
// The three sequences from the task are replayed here: an IPv6 refusal
// followed by an IPv4 answer, a keep-alive probe that times out, and a healthy
// directory answering 200. The assertion is the task's acceptance bound: no
// more than two preemptive rebuilds in any minute.

#include <cstdint>
#include <cstdio>
#include <string>
#include <vector>

#include "net/directory_keepalive.h"

namespace {

int checks = 0;
int failures = 0;

void expect(bool value, const char* description) {
  ++checks;
  if (value) return;
  ++failures;
  std::fprintf(stderr, "FAIL: %s\n", description);
}

using molink::net::address_family;
using molink::net::classify_send_result;
using molink::net::family_preference;
using molink::net::keepalive_action;
using molink::net::keepalive_decision;
using molink::net::keepalive_policy;
using molink::net::next_dial_index;
using molink::net::reconnect_budget;
using molink::net::send_outcome;

const std::string kIpv6a = "240e:390:9064:b582::e3c";
const std::string kIpv6b = "240e:390:9064:b582::e3d";
const std::string kIpv4 = "60.162.238.12";

// A non-zero transport status: what libuv reports as UV_ECONNRESET. The test
// stays free of <uv.h> - classify_send_result only cares whether the status
// is zero.
constexpr int kReset = -104;

// ---------------------------------------------------------------------------
// Address family
// ---------------------------------------------------------------------------

void test_family_classification() {
  expect(molink::net::address_family_of(kIpv4) == address_family::ipv4,
         "a dotted quad is IPv4");
  expect(molink::net::address_family_of(kIpv6a) == address_family::ipv6,
         "a colon-bearing literal is IPv6");
  expect(molink::net::address_family_of("molink.ssvr.top") ==
             address_family::name,
         "a host name has no family preference");
}

// ---------------------------------------------------------------------------
// Family preference: a refusal on one family demotes it for the next dial
// ---------------------------------------------------------------------------

void test_refused_family_is_demoted() {
  family_preference preference;
  const std::int64_t now = 1000;
  const std::vector<std::string> resolved = {kIpv6a, kIpv4};
  expect(preference.order(resolved, now) == resolved,
         "with no observation the resolver order is kept");

  preference.note_failure(address_family::ipv6, now);
  const std::vector<std::string> reordered = preference.order(resolved, now);
  expect(reordered.size() == 2, "both addresses survive the reorder");
  expect(reordered[0] == kIpv4,
         "the family that refused is no longer tried first");
  expect(reordered[1] == kIpv6a,
         "the refused address is deferred, not dropped");

  // The memory is short: a fixed server is re-probed after two minutes.
  expect(preference.demoted(address_family::ipv6, now),
         "the demotion is in force at once");
  expect(preference.demoted(address_family::ipv6,
                            now + family_preference::kDemotionMs - 1),
         "the demotion holds just short of two minutes");
  expect(!preference.demoted(address_family::ipv6,
                             now + family_preference::kDemotionMs),
         "a stale demotion expires after two minutes");
  expect(preference.order(resolved, now + family_preference::kDemotionMs + 1) ==
             resolved,
         "the resolver order returns once the demotion expires");

  // One success clears the demotion, so a recovered network is not penalised.
  preference.note_success(address_family::ipv6, now);
  expect(preference.order(resolved, now) == resolved,
         "a success on the family clears its demotion");
}

void test_family_reorder_is_stable() {
  family_preference preference;
  preference.note_failure(address_family::ipv6, 0);
  const std::vector<std::string> resolved = {kIpv6a, kIpv6b, kIpv4};
  const std::vector<std::string> ordered = preference.order(resolved, 0);
  expect(ordered.size() == 3, "all three addresses are kept");
  expect(ordered[0] == kIpv4, "the reachable family moves to the front");
  expect(ordered[1] == kIpv6a && ordered[2] == kIpv6b,
         "order inside a family is preserved");
}

// ---------------------------------------------------------------------------
// One refusal switches family instead of walking six IPv6 entries
// ---------------------------------------------------------------------------

void test_one_refusal_switches_family() {
  // A resolver that puts six IPv6 entries ahead of the one reachable IPv4
  // address is exactly what "do not pay six refusals" is about.
  const std::vector<std::string> ordered = {
      "240e:390:9064:b582::1", "240e:390:9064:b582::2",
      "240e:390:9064:b582::3", "240e:390:9064:b582::4",
      "240e:390:9064:b582::5", "240e:390:9064:b582::6", kIpv4};
  std::vector<char> tried(ordered.size(), 0);

  // First dial, nothing failed yet: the resolver's head is tried.
  std::size_t index = next_dial_index(ordered, tried, address_family::name);
  expect(index == 0, "the first dial starts at the resolver's head");
  tried[index] = 1;

  // The IPv6 attempt refused: the next untried address of another family is
  // chosen immediately, skipping the five remaining IPv6 entries.
  index = next_dial_index(ordered, tried, address_family::ipv6);
  expect(index == 6, "one IPv6 refusal jumps straight to the IPv4 address");
  tried[index] = 1;

  // With only same-family entries left, they are still dialled.
  index = next_dial_index(ordered, tried, address_family::ipv6);
  expect(index == 1, "the remaining same-family addresses are still tried");
  tried[index] = 1;

  // Exhaustion reports a past-the-end index rather than looping.
  tried.assign(ordered.size(), 1);
  expect(next_dial_index(ordered, tried, address_family::ipv6) ==
             ordered.size(),
         "an exhausted plan reports past-the-end");
}

void test_one_refusal_switches_family_ipv4_first() {
  // The mirror case: a demoted IPv4 that refuses against an IPv6-only host.
  const std::vector<std::string> ordered = {kIpv4, "10.0.0.9", kIpv6a};
  std::vector<char> tried(ordered.size(), 0);
  tried[0] = 1;
  expect(next_dial_index(ordered, tried, address_family::ipv4) == 2,
         "an IPv4 refusal jumps to the IPv6 address");
}

// ---------------------------------------------------------------------------
// Keep-alive: the 30 s heartbeat probes instead of rebuilding
// ---------------------------------------------------------------------------

void test_heartbeat_does_not_rebuild() {
  const keepalive_policy policy;
  // The heartbeat runs every 30 s and the directory's idle sweep is 60 s, so
  // the connection the heartbeat finds is healthy and must be probed.
  expect(keepalive_decision(30000, policy) == keepalive_action::probe,
         "a 30 s idle connection is probed, not retired");
  expect(keepalive_decision(30009, policy) == keepalive_action::probe,
         "the exact observed gap is a probe");
  expect(keepalive_decision(30000, policy) != keepalive_action::rebuild,
         "the 30 s heartbeat never triggers a preemptive rebuild");
  // A burst of requests reuses the connection silently.
  expect(keepalive_decision(0, policy) == keepalive_action::reuse,
         "a just-used connection is reused silently");
  expect(keepalive_decision(3999, policy) == keepalive_action::reuse,
         "within the probe threshold the reuse is silent");
  expect(keepalive_decision(4000, policy) == keepalive_action::probe,
         "at the probe threshold the send is logged as a probe");
  // Only a connection past the directory's own sweep is retired up front.
  expect(keepalive_decision(policy.rebuild_after_ms, policy) ==
             keepalive_action::rebuild,
         "a connection past the peer's idle sweep is rebuilt");
  expect(policy.rebuild_after_ms > 30000,
         "the rebuild limit is above the heartbeat gap");
  expect(policy.rebuild_after_ms < 60000,
         "the rebuild limit is below the directory's 60 s idle sweep");
}

// ---------------------------------------------------------------------------
// The reconnect budget: never more than two per minute
// ---------------------------------------------------------------------------

void test_reconnect_budget() {
  reconnect_budget budget;
  const std::int64_t start = 1000000;
  expect(budget.allow(start), "the first rebuild is allowed");
  budget.note(start);
  expect(budget.allow(start + 1000), "the second rebuild is allowed");
  budget.note(start + 1000);
  expect(!budget.allow(start + 2000),
         "the third rebuild in the window is refused");
  expect(budget.allow(start + reconnect_budget::kWindowMs),
         "the window slides: the oldest rebuild no longer counts");
  expect(budget.count_within(start + 2000) == 2,
         "the window holds at most two rebuilds");
}

// ---------------------------------------------------------------------------
// The three sequences from the task, end to end over the pure decisions
// ---------------------------------------------------------------------------

void test_task_sequences() {
  // Sequence 1: the directory returns IPv6 first and refuses it; IPv4 answers
  // 200. The family preference sends the next dial to IPv4 first, so no
  // refusal is paid again, and the heartbeat never rebuilds.
  family_preference preference;
  reconnect_budget budget;
  keepalive_policy policy;
  std::int64_t now = 0;
  const std::vector<std::string> resolved = {kIpv6a, kIpv4};

  // Request 1: IPv6 refused.
  {
    const std::vector<std::string> ordered = preference.order(resolved, now);
    expect(ordered[0] == kIpv6a, "the first dial follows the resolver order");
    preference.note_failure(address_family::ipv6, now);
  }
  // Request 2 (one second later, p2p poll): IPv4 is dialled first, answers.
  now += 1000;
  {
    const std::vector<std::string> ordered = preference.order(resolved, now);
    expect(ordered[0] == kIpv4, "the second dial starts on the reachable family");
    preference.note_success(address_family::ipv4, now);
  }

  // Sequence 2: the heartbeat fires every 30 s. Each gap is a probe, and the
  // budget is never touched, so a healthy directory sees no rebuild at all.
  int rebuilds = 0;
  for (int beat = 0; beat < 6; ++beat) {
    now += 30000;
    const long long idle_ms = 30000;
    const keepalive_action action = keepalive_decision(idle_ms, policy);
    if (action == keepalive_action::rebuild && budget.allow(now)) {
      budget.note(now);
      ++rebuilds;
    }
  }
  expect(rebuilds == 0,
         "a healthy 30 s heartbeat performs no preemptive rebuild");
  expect(budget.count_within(now) == 0,
         "the reconnect budget is untouched by healthy heartbeats");

  // Sequence 3: a directory that starts dropping idle connections fast enough
  // to cross the rebuild limit on every heartbeat. The budget is a sliding
  // window, not a fixed per-minute bucket: over 80 s it admits at most four
  // rebuilds, but no 60 s stretch ever holds more than two.
  rebuilds = 0;
  std::vector<std::int64_t> rebuild_at;
  for (int beat = 0; beat < 20; ++beat) {  // 4 s apart for 80 s
    now += 4000;
    if (keepalive_decision(60000, policy) == keepalive_action::rebuild &&
        budget.allow(now)) {
      budget.note(now);
      rebuild_at.push_back(now);
      ++rebuilds;
    }
  }
  expect(rebuilds == 4,
         "a hostile directory is capped to four rebuilds over 80 s");
  bool window_ok = true;
  for (std::size_t i = 0; i < rebuild_at.size(); ++i) {
    for (std::size_t j = i; j < rebuild_at.size(); ++j) {
      if (rebuild_at[j] - rebuild_at[i] < reconnect_budget::kWindowMs &&
          j - i + 1 > reconnect_budget::kMaxPerWindow) {
        window_ok = false;
      }
    }
  }
  expect(window_ok,
         "no 60 s window holds more than two preemptive rebuilds");

  // The same bound, measured as a sliding window over the last minute.
  expect(budget.count_within(now) <= 2,
         "no one-minute window holds more than two preemptive rebuilds");
}

// ---------------------------------------------------------------------------
// What a failed send does
// ---------------------------------------------------------------------------

void test_send_outcomes() {
  expect(classify_send_result(true, false, false, 0) ==
             send_outcome::delivered,
         "a response on a fresh connection is a delivery");
  expect(classify_send_result(false, false, false, kReset) ==
             send_outcome::retry_fresh,
         "a reset on a reused connection is retried fresh");
  expect(classify_send_result(true, false, false, kReset) ==
             send_outcome::failed,
         "a reset on a fresh connection is reported");
  expect(classify_send_result(false, true, false, kReset) ==
             send_outcome::retry_fresh,
         "a failed write on a reused connection was never delivered, so even a POST retries");
  // A timeout may have reached the server: only an idempotent GET repeats.
  expect(classify_send_result(false, false, true, 0) ==
             send_outcome::retry_fresh,
         "a timed-out GET on a reused connection is retried fresh");
  expect(classify_send_result(false, true, true, 0) ==
             send_outcome::failed,
         "a timed-out POST is reported, never repeated");
  expect(classify_send_result(true, true, true, 0) ==
             send_outcome::failed,
         "a timeout on a fresh connection is reported");
}

}  // namespace

int main() {
  test_family_classification();
  test_refused_family_is_demoted();
  test_family_reorder_is_stable();
  test_one_refusal_switches_family();
  test_one_refusal_switches_family_ipv4_first();
  test_heartbeat_does_not_rebuild();
  test_reconnect_budget();
  test_task_sequences();
  test_send_outcomes();
  std::printf("directory_keepalive: %d checks, %d failures\n", checks,
              failures);
  return failures == 0 ? 0 : 1;
}
