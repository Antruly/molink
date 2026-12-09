#pragma once

#include <string>
#include <vector>

// Local interface addresses: the one place that asks the OS which addresses
// this machine can be reached on.
//
// Before this header the interface walk lived in util.cpp behind
// `#if defined(_WIN32)`, so every test target that linked util.cpp also had to
// link Winsock and IP Helper, and the two branches disagreed about what is
// worth advertising: Windows skipped neither 127/8 nor APIPA, the POSIX branch
// dropped docker0 by name only. The decision rules are pure functions here and
// the enumeration only feeds them whatever the OS reported, so one test covers
// both ports of the walk.

namespace molink::platform {

/// True when `text` is an IPv6 address a remote peer can dial: well formed, not
/// loopback (::1), not the unspecified address (::), not IPv4-mapped, not
/// multicast and not link-local (fe80::/10 carries a scope id the peer cannot
/// reuse).
bool ipv6_reachable(const std::string& text);

/// True when `text` is an IPv4 address a remote peer can dial: well formed, not
/// in 127/8, not 0/8, not multicast/reserved (>= 224) and not link-local
/// (169.254/16 is what a host without DHCP calls its own address).
bool ipv4_reachable(const std::string& text);

/// RFC 1918: the address a directory server prefers when both ends share a
/// LAN.
bool ipv4_is_private(const std::string& text);

/// Append `text` unless it is empty or already present; interface order is
/// preserved, so the first spelling of an address is the one kept.
void append_unique(std::vector<std::string>& addresses,
                   const std::string& text);

/// Stable-partition a list so private addresses come first, keeping interface
/// order inside each group. The settings page and the directory show the LAN
/// address first because that is the one a nearby peer can use.
void sort_private_first(std::vector<std::string>& addresses);

/// Non-loopback IPv4 addresses of this machine, LAN addresses first, in
/// interface order.
std::vector<std::string> local_ipv4_addresses();

/// IPv6 addresses of this host that a peer can dial, loopback and link-local
/// excluded.
std::vector<std::string> local_ipv6_addresses();

/// True when an interface may carry a link-local multicast beacon: it is up,
/// it reports the multicast capability and it is not the loopback device
/// (nothing sent on loopback leaves this host). The three facts are passed in
/// rather than read, so one test covers the rule for both ports.
bool interface_carries_multicast(bool up, bool multicast, bool loopback);

/// Interface indexes a link-local multicast group can be joined on — the value
/// `sin6_scope_id` and `IPV6_MULTICAST_IF` want — in OS order, duplicates
/// removed. Empty when the OS reports no usable interface, which is a normal
/// result on a machine with no network.
std::vector<unsigned> multicast_interface_indexes();

}  // namespace molink::platform
