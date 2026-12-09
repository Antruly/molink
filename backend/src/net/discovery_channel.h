#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

#include "platform/socket.h"

namespace molink {

/// One multicast beacon channel: a socket joined to one group, either IPv4 or
/// IPv6.
///
/// The two families are separate objects instead of two branches in the beacon
/// loop because they differ in more than the address: IPv6 needs a membership
/// per interface and names the interface on every send, while IPv4 joins once
/// on the wildcard address. Callers see the same open/send/receive.
class discovery_channel {
 public:
  enum class receive_state {
    /// One datagram was read.
    datagram,
    /// The receive deadline expired; nothing arrived.
    idle,
    /// The socket failed for a reason that is not an idle timeout.
    error,
  };

  /// Opens a channel for `family` (`AF_INET` or `AF_INET6`) bound to `bind_port`
  /// (0 lets the stack choose) and joined to `group`. Null when the socket
  /// cannot be created or bound, and for IPv6 also when no interface accepts
  /// the membership — a v6 join with nowhere to go would send beacons that never
  /// leave the host. `note` (optional) receives the reason, for the diagnostic
  /// log.
  static std::unique_ptr<discovery_channel> open(int family, std::uint16_t bind_port,
                                                 const std::string& group,
                                                 std::string* note = nullptr);

  ~discovery_channel();
  discovery_channel(const discovery_channel&) = delete;
  discovery_channel& operator=(const discovery_channel&) = delete;

  int family() const { return family_; }
  /// The port the socket ended up bound to; a caller that asked for 0 reads the
  /// stack's choice here.
  std::uint16_t local_port() const { return local_port_; }
  /// Interfaces the group was joined on (1 for IPv4, which joins the wildcard
  /// address; 0 never happens on an open channel).
  std::size_t interface_count() const { return interfaces_.size(); }

  /// Sends `body` to the group on every joined interface, addressed to
  /// `port` — the shared beacon port in production, the peer's own port in a
  /// test.
  void send(const std::string& body, std::uint16_t port);

  /// Waits (up to the receive deadline) for one datagram. On a datagram,
  /// `source` holds the sender's address text and `link_local` reports whether
  /// that address carries a scope id a peer cannot reuse — a link-local sender
  /// has to name its dialable address in the payload instead.
  receive_state receive(std::string& body, std::string& source,
                        bool& link_local);

 private:
  discovery_channel() = default;

  bool join_group();

  platform::socket_handle socket_ = platform::invalid_socket;
  int family_ = 0;
  std::string group_;
  std::uint16_t bind_port_ = 0;
  std::uint16_t local_port_ = 0;
  std::vector<unsigned> interfaces_;
};

}  // namespace molink
