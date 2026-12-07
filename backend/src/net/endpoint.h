#pragma once

#include <cstdint>
#include <string>

// One text form for "where to dial": `host`, `host:port`, `[v6]`, `[v6]:port`.
//
// Before this header the same string was picked apart in three places with
// three different answers: the p2p manager split on the last colon (which turns
// a bare `2001:db8::1` into host `2001:db8:` port 1), the allowlist matched
// loopback by a handful of string compares, and the lock state compared the
// peer address with `==`. The grammar and the classification live here once,
// as pure functions over text, so the split can be asserted without a socket.

namespace molink::net {

enum class address_family {
  /// Not an IP literal: a DNS name, "localhost", or something we can dial
  /// through the resolver.
  name,
  ipv4,
  ipv6,
};

struct endpoint {
  /// Address without brackets. An IPv6 scope id (`fe80::1%eth0`) is kept as
  /// written: it names the interface on *this* host and must not be normalized
  /// away.
  std::string host;
  /// 0 when the text carried no port. A caller that knows the default fills it
  /// in; nothing here invents a port.
  std::uint16_t port = 0;
  address_family family = address_family::name;
};

/// Parse `text` into @p out.
///
/// Accepted, in this order:
///   1. `[v6]` / `[v6]:port` — the unambiguous form.
///   2. `v6:port` without brackets — what socket APIs print
///      (`juice_get_selected_addresses` yields `2001:db8::1:28418`). The split
///      only happens when the left side is a well-formed IPv6 literal and the
///      right side is a decimal port, so `2001:db8::1` stays a bare address.
///   3. `v4`, `v4:port`, `name`, `name:port`.
///   4. bare `v6`.
///
/// Rule 2 before rule 4 means `::1:28418` is read as host `::1` port 28418
/// even though the whole string is also a valid IPv6 address. Callers that
/// build these strings should use [] whenever a port is present — that form is
/// the one this function emits through format_endpoint().
///
/// Returns false for empty text, an unclosed bracket, a port that is not
/// 1..65535, a bracket around something that is not IPv6, or a "name" carrying
/// characters that cannot be a host (`/`, `?`, `#`, `@`, whitespace).
bool parse_endpoint(const std::string& text, endpoint& out);

/// Same as above, but a missing port becomes @p default_port.
bool parse_endpoint(const std::string& text, std::uint16_t default_port,
                    endpoint& out);

/// `[host]:port` for IPv6, `host:port` otherwise; just `host` when port is 0.
/// A host that already carries brackets is not bracketed twice.
std::string format_endpoint(const endpoint& value);

/// True for 127.0.0.0/8, ::1, their IPv4-mapped spellings, and "localhost".
/// Brackets are tolerated so a copied `[::1]` can be passed straight through.
bool is_loopback_address(const std::string& text);

/// True for addresses that are not globally routable and therefore only
/// meaningful on a LAN: RFC 1918, 169.254/16, 100.64/10, fc00::/7, fe80::/10,
/// plus ::1. Loopback counts as private here; use is_loopback_address() when
/// the distinction matters.
bool is_private_address(const std::string& text);

}  // namespace molink::net
