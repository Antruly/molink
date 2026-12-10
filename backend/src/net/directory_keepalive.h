#pragma once

// Keep-alive reuse, address-family demotion and the preemptive-reconnect budget
// for the directory HTTP transport.
//
// Pure decisions only: the transport feeds in what it observed (how long a
// cached connection sat idle, which address family refused, whether a send
// completed or timed out) and gets back what to do. The unit test drives the
// same functions with the sequences from the task - an IPv6 refusal followed
// by an IPv4 answer, a keep-alive probe that times out, and a healthy
// directory answering 200 - and asserts the transport cannot enter more than
// two preemptive rebuilds per minute.

#include <cstddef>
#include <cstdint>
#include <deque>
#include <string>
#include <vector>

#include "net/endpoint.h"

namespace molink::net {

/// The family of a resolved address, using the shared `address_family` from
/// net/endpoint.h: a dotted quad is `ipv4`, an IPv6 literal `ipv6`. Anything
/// that is not an IP literal (a host name, a Unix path) is `name` and is
/// never demoted by the family preference.
inline address_family address_family_of(const std::string& address) {
  endpoint parsed;
  if (!parse_endpoint(address, parsed)) return address_family::name;
  return parsed.family;
}

/// Remembers a family that just refused so the next dial does not start on it.
///
/// A refusal is specific to the address, but a directory that only listens on
/// IPv4 (the common single-stack deployment) refuses every IPv6 address the
/// resolver returned. Resolution order then puts the unreachable family first
/// on every request, and each one pays a refused connect - the log showed the
/// IPv6 attempt at the head of every keep-alive rebuild. The memory is short
/// (two minutes) so a fixed server, a changed network or a roaming host is
/// re-probed automatically, and a success clears it at once.
class family_preference {
 public:
  static constexpr std::int64_t kDemotionMs = 120000;

  void note_failure(address_family family, std::int64_t now_ms) {
    const std::size_t slot = slot_of(family);
    if (slot < 2) demoted_until_[slot] = now_ms + kDemotionMs;
  }

  void note_success(address_family family, std::int64_t now_ms) {
    (void)now_ms;
    const std::size_t slot = slot_of(family);
    if (slot < 2) demoted_until_[slot] = 0;
  }

  bool demoted(address_family family, std::int64_t now_ms) const {
    const std::size_t slot = slot_of(family);
    return slot < 2 && now_ms < demoted_until_[slot];
  }

  /// `resolved` in dial order. A demoted family moves behind the other one;
  /// order inside a family is preserved exactly.
  std::vector<std::string> order(const std::vector<std::string>& resolved,
                                 std::int64_t now_ms) const {
    const bool demote_v4 = demoted(address_family::ipv4, now_ms);
    const bool demote_v6 = demoted(address_family::ipv6, now_ms);
    if (demote_v4 == demote_v6) return resolved;
    std::vector<std::string> preferred;
    std::vector<std::string> deferred;
    for (const std::string& address : resolved) {
      const address_family family = address_family_of(address);
      const bool mine = (family == address_family::ipv4 && demote_v4) ||
                        (family == address_family::ipv6 && demote_v6);
      (mine ? deferred : preferred).push_back(address);
    }
    preferred.insert(preferred.end(), deferred.begin(), deferred.end());
    return preferred;
  }

 private:
  static std::size_t slot_of(address_family family) {
    switch (family) {
      case address_family::ipv4: return 0;
      case address_family::ipv6: return 1;
      case address_family::name: break;
    }
    return 2;
  }

  std::int64_t demoted_until_[2] = {0, 0};
};

/// Index of the next address to dial, or `addresses.size()` when the plan is
/// exhausted.
///
/// `tried` marks the entries already consumed. An untried address of a family
/// *different* from `failed_family` (the one whose attempt just failed) is
/// preferred over any other, so a single refusal on an unreachable family
/// switches to the other family immediately instead of walking through the
/// rest of the list. With more than one address per family this is what keeps
/// "a resolver that returned six IPv6 entries and one IPv4 entry" from paying
/// six refusals before the working address.
inline std::size_t next_dial_index(const std::vector<std::string>& addresses,
                                   const std::vector<char>& tried,
                                   address_family failed_family) {
  std::size_t same_family = addresses.size();
  for (std::size_t i = 0; i < addresses.size(); ++i) {
    if (i < tried.size() && tried[i] != 0) continue;
    if (address_family_of(addresses[i]) != failed_family) return i;
    if (same_family == addresses.size()) same_family = i;
  }
  return same_family;
}

// ---------------------------------------------------------------------------
// Keep-alive reuse
// ---------------------------------------------------------------------------

enum class keepalive_action {
  reuse,    ///< send on the cached connection without ceremony
  probe,    ///< send on it, but log the send as the keep-alive probe
  rebuild,  ///< retire it and dial a fresh connection first
};

/// When a cached connection is reused, probed or retired.
///
/// There is no application-level keep-alive frame in HTTP/1.1: the next
/// request *is* the keep-alive, and between requests the only liveness signal
/// is what the OS sends (TCP keepalive, enabled on connect). The directory
/// closes a connection that has seen no bytes for 60 s (uvcpp_web_app's
/// slowloris sweep), which is longer than the heartbeat's 30 s cadence, so an
/// idle connection the heartbeat finds is not dead - it must be probed, not
/// preemptively rebuilt. Rebuilding on a fixed short limit is what produced
/// `keepalive stale after 30010ms, reconnecting` and a fresh TLS handshake
/// every 30 s.
struct keepalive_policy {
  /// From this idle age on, the next send is logged as the keep-alive probe.
  std::int64_t probe_after_ms = 4000;
  /// From this idle age on, the connection is retired. Kept below the
  /// directory's 60 s idle sweep but well above the 30 s heartbeat, so a
  /// healthy heartbeat never rebuilds while a genuinely abandoned connection
  /// still cannot be reused.
  std::int64_t rebuild_after_ms = 50000;
};

inline keepalive_action keepalive_decision(std::int64_t idle_ms,
                                           const keepalive_policy& policy) {
  if (idle_ms < 0) return keepalive_action::reuse;
  if (idle_ms >= policy.rebuild_after_ms) return keepalive_action::rebuild;
  if (idle_ms >= policy.probe_after_ms) return keepalive_action::probe;
  return keepalive_action::reuse;
}

/// Rolling-window limiter for *preemptive* rebuilds.
///
/// A directory (or a NAT in front of it) that keeps dropping idle connections
/// would otherwise turn every heartbeat into a fresh TLS handshake. Once the
/// budget is spent the connection is probed instead: the send either works or
/// fails, and a failed probe is retried once on a fresh connection. Either way
/// the rebuild is driven by an observed failure instead of a timer.
class reconnect_budget {
 public:
  static constexpr std::size_t kMaxPerWindow = 2;
  static constexpr std::int64_t kWindowMs = 60000;

  bool allow(std::int64_t now_ms) const {
    return count_within(now_ms) < static_cast<int>(kMaxPerWindow);
  }

  void note(std::int64_t now_ms) {
    prune(now_ms);
    at_.push_back(now_ms);
  }

  int count_within(std::int64_t now_ms) const {
    int count = 0;
    for (std::int64_t at : at_) {
      if (now_ms - at < kWindowMs) ++count;
    }
    return count;
  }

 private:
  void prune(std::int64_t now_ms) {
    while (!at_.empty() && now_ms - at_.front() >= kWindowMs) at_.pop_front();
  }

  std::deque<std::int64_t> at_;
};

// ---------------------------------------------------------------------------
// What to do with a failed send
// ---------------------------------------------------------------------------

enum class send_outcome {
  delivered,    ///< a response arrived
  retry_fresh,  ///< retry once on a newly dialled connection
  failed,       ///< report the failure
};

/// A request that fails to start on a *reused* connection has not been
/// delivered: a half-dead keep-alive socket fails the write before any byte
/// leaves, so retrying it once on a fresh connection cannot deliver it twice.
///
/// A timeout is different - the request may have reached the server - so only
/// an idempotent GET is retried after one; a POST is reported as failed. A
/// failure on a connection this call dialled is never retried.
inline send_outcome classify_send_result(bool fresh_connection, bool post,
                                         bool timed_out, int status) {
  if (!timed_out && status == 0) return send_outcome::delivered;
  if (fresh_connection) return send_outcome::failed;
  if (timed_out && post) return send_outcome::failed;
  return send_outcome::retry_fresh;
}

/// Delay before the *pending poll* is retried after one failed request.
///
/// The poll runs every second and its request is a GET, which the transport
/// already retries once on a fresh connection after a timeout; a failure that
/// reaches the poller therefore follows a real attempt. Backing off with
/// `pending_backoff_ms` (1 s, 2 s, 4 s, 8 s, capped at 15 s) keeps a directory
/// that is refusing or timing out from being hit every second.
///
/// The keep-alive itself is never allowed to drive this: a probe that succeeds
/// resets the counter, and a probe that fails is absorbed by the transport's
/// own retry, so a healthy directory never leaves the 1 s cadence.
///
/// Defined in directory_keepalive.cpp: the pacing itself is shared with the
/// stage header's `pending_backoff_ms`, whose <uv.h> include must not leak
/// into this pure header.
int pending_retry_delay_ms(int consecutive_failures);

/// What the pending poll does after a failed request.
///
/// The transport retries a failed GET once on a fresh connection, so the first
/// failure that reaches the poller has already been tried twice. It must not
/// slow the poll down on its own: a single blip (one lost probe, one NAT
/// rebind) would otherwise stretch the healthy 1 s idle poll to 2 s and delay
/// the next viewer's welcome. Only a *repeated* failure is an outage and pays
/// the exponential backoff, counted from the first failure so the second one
/// waits 2 s rather than restarting at 1 s.
struct pending_poll_retry {
  /// 0 = poll again on the next tick; > 0 = wait this long first.
  int delay_ms = 0;
  /// True when this failure is the second or later in a row.
  bool sustained = false;
};

inline pending_poll_retry pending_poll_decision(int consecutive_failures) {
  pending_poll_retry decision;
  if (consecutive_failures <= 1) return decision;
  decision.sustained = true;
  decision.delay_ms = pending_retry_delay_ms(consecutive_failures);
  return decision;
}

}  // namespace molink::net
