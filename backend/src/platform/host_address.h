#pragma once

// Host-name questions the core asks the OS about *other* machines:
//
//   * the numeric literal a relay endpoint needs (uvcpp's TCP/QUIC clients
//     take an address, not a name),
//   * the local source address this machine gets when it dials that endpoint
//     (advertised to the directory so a nearby connector dials the LAN
//     address instead of a VPN or a virtual adapter).
//
// Both used to sit in server_client.cpp behind `#if defined(_WIN32)` blocks
// that duplicated the whole getaddrinfo/getsockname/inet_ntop sequence once for
// Winsock and once for POSIX. The socket primitives come from
// platform/socket.h, so this header has one implementation on every platform.

#include <cstdint>
#include <string>

namespace molink::platform {

/// Resolve @p host (a name or an address literal) to a numeric literal.
///
/// Returns false when the name does not resolve or the answer is neither
/// IPv4 nor IPv6; @p out is cleared in that case and on success holds the
/// first answer as returned by the resolver.
bool resolve_numeric_host(const std::string& host, std::string& out);

/// The local address the OS picks when it sends a datagram to @p host:$p port.
///
/// A UDP connect performs no handshake: it only installs the route, so
/// getsockname() reports the interface address that route uses. Empty when the
/// name does not resolve or no route exists. @p host may be a name or a literal
/// without brackets.
std::string route_local_address(const std::string& host, uint16_t port);

}  // namespace molink::platform
