#include "net/discovery_channel.h"

#include <cstring>

#include "platform/net_addresses.h"

namespace molink {
namespace {

/// Long enough that the beacon loop wakes about four times a second, short
/// enough that shutdown is not felt. The loop sends a beacon every 2 s.
constexpr int kReceiveTimeoutMs = 250;

/// A v6 source in fe80::/10 is the sender's link-local address: it carries the
/// interface it arrived on, so the peer that receives it cannot dial it back.
bool ipv6_is_link_local(const in6_addr& address) {
  const auto* bytes = reinterpret_cast<const unsigned char*>(&address);
  return bytes[0] == 0xfe && (bytes[1] & 0xc0) == 0x80;
}

}  // namespace

discovery_channel::~discovery_channel() { platform::close_socket(socket_); }

std::unique_ptr<discovery_channel> discovery_channel::open(
    int family, std::uint16_t bind_port, const std::string& group,
    std::string* note) {
  auto fail = [note](const char* reason) {
    if (note != nullptr) *note = reason;
    return nullptr;
  };

  platform::socket_system_ready();
  const platform::socket_handle fd = ::socket(family, SOCK_DGRAM, 0);
  if (fd == platform::invalid_socket) return fail("socket_failed");

  std::unique_ptr<discovery_channel> channel(new discovery_channel());
  channel->socket_ = fd;
  channel->family_ = family;
  channel->group_ = group;
  channel->bind_port_ = bind_port;

  platform::set_reuse_address(fd);
  if (family == AF_INET6) {
    // A dual-stack socket would also pick up IPv4 beacons the v4 channel
    // already handles, and the source would arrive as ::ffff:x.y.z.w.
    const int only = 1;
    ::setsockopt(fd, IPPROTO_IPV6, IPV6_V6ONLY,
                 reinterpret_cast<const char*>(&only), sizeof(only));
  }

  if (!channel->join_group()) {
    if (note != nullptr) *note = "join_failed";
    return nullptr;
  }
  platform::set_receive_timeout(fd, kReceiveTimeoutMs);
  return channel;
}

bool discovery_channel::join_group() {
  if (family_ == AF_INET6) {
    sockaddr_in6 local{};
    local.sin6_family = AF_INET6;
    local.sin6_port = htons(bind_port_);
    local.sin6_addr = in6addr_any;
    if (::bind(socket_, reinterpret_cast<sockaddr*>(&local), sizeof(local)) !=
        0) {
      return false;
    }
    platform::socket_length local_len = sizeof(local);
    if (::getsockname(socket_, reinterpret_cast<sockaddr*>(&local),
                      &local_len) == 0) {
      local_port_ = ntohs(local.sin6_port);
    }

    ipv6_mreq membership{};
    if (::inet_pton(AF_INET6, group_.c_str(), &membership.ipv6mr_multiaddr) !=
        1) {
      return false;
    }
    // IPv6 memberships are per interface; the stack will not guess one.
    for (const unsigned index : platform::multicast_interface_indexes()) {
      membership.ipv6mr_interface = index;
      if (::setsockopt(socket_, IPPROTO_IPV6, IPV6_JOIN_GROUP,
                       reinterpret_cast<const char*>(&membership),
                       sizeof(membership)) == 0) {
        interfaces_.push_back(index);
      }
    }
    if (interfaces_.empty()) return false;

    unsigned char hops = 1;
    ::setsockopt(socket_, IPPROTO_IPV6, IPV6_MULTICAST_HOPS,
                 reinterpret_cast<const char*>(&hops), sizeof(hops));
    unsigned char loop = 1;
    ::setsockopt(socket_, IPPROTO_IPV6, IPV6_MULTICAST_LOOP,
                 reinterpret_cast<const char*>(&loop), sizeof(loop));
    return true;
  }

  sockaddr_in local{};
  local.sin_family = AF_INET;
  local.sin_port = htons(bind_port_);
  local.sin_addr.s_addr = htonl(INADDR_ANY);
  if (::bind(socket_, reinterpret_cast<sockaddr*>(&local), sizeof(local)) != 0) {
    return false;
  }
  platform::socket_length local_len = sizeof(local);
  if (::getsockname(socket_, reinterpret_cast<sockaddr*>(&local), &local_len) ==
      0) {
    local_port_ = ntohs(local.sin_port);
  }

  ip_mreq membership{};
  if (::inet_pton(AF_INET, group_.c_str(), &membership.imr_multiaddr) != 1) {
    return false;
  }
  membership.imr_interface.s_addr = htonl(INADDR_ANY);
  // A host with no multicast route still gets a usable socket: the send path
  // reports its own errors and IPv4 discovery has always been best effort.
  ::setsockopt(socket_, IPPROTO_IP, IP_ADD_MEMBERSHIP,
               reinterpret_cast<const char*>(&membership), sizeof(membership));
  interfaces_.push_back(0);

  unsigned char ttl = 1;
  ::setsockopt(socket_, IPPROTO_IP, IP_MULTICAST_TTL,
               reinterpret_cast<const char*>(&ttl), sizeof(ttl));
  unsigned char loop = 1;
  ::setsockopt(socket_, IPPROTO_IP, IP_MULTICAST_LOOP,
               reinterpret_cast<const char*>(&loop), sizeof(loop));
  return true;
}

void discovery_channel::send(const std::string& body, std::uint16_t port) {
  if (socket_ == platform::invalid_socket) return;

  if (family_ == AF_INET6) {
    sockaddr_in6 group{};
    group.sin6_family = AF_INET6;
    group.sin6_port = htons(port);
    if (::inet_pton(AF_INET6, group_.c_str(), &group.sin6_addr) != 1) return;
    for (const unsigned index : interfaces_) {
      // Both the socket option and the scope id are set: the option picks the
      // outgoing link, the scope id keeps the destination unambiguous when the
      // host has several interfaces on the same link-local group.
      const int ifindex = static_cast<int>(index);
      ::setsockopt(socket_, IPPROTO_IPV6, IPV6_MULTICAST_IF,
                   reinterpret_cast<const char*>(&ifindex), sizeof(ifindex));
      group.sin6_scope_id = index;
      ::sendto(socket_, body.data(), static_cast<int>(body.size()), 0,
               reinterpret_cast<sockaddr*>(&group), sizeof(group));
    }
    return;
  }

  sockaddr_in group{};
  group.sin_family = AF_INET;
  group.sin_port = htons(port);
  if (::inet_pton(AF_INET, group_.c_str(), &group.sin_addr) != 1) return;
  ::sendto(socket_, body.data(), static_cast<int>(body.size()), 0,
           reinterpret_cast<sockaddr*>(&group), sizeof(group));
}

discovery_channel::receive_state discovery_channel::receive(
    std::string& body, std::string& source, bool& link_local) {
  if (socket_ == platform::invalid_socket) return receive_state::error;

  char buffer[2048];
  sockaddr_storage from{};
  platform::socket_length from_len = sizeof(from);
  const int received =
      static_cast<int>(::recvfrom(socket_, buffer, static_cast<int>(sizeof(buffer)),
                                  0, reinterpret_cast<sockaddr*>(&from),
                                  &from_len));
  if (received <= 0) {
    if (received < 0 && platform::error_read_idle(platform::socket_error())) {
      return receive_state::idle;
    }
    return receive_state::error;
  }

  body.assign(buffer, static_cast<std::size_t>(received));
  link_local = false;
  source.clear();
  char text[INET6_ADDRSTRLEN] = {};
  if (from.ss_family == AF_INET6) {
    const auto* address = reinterpret_cast<const sockaddr_in6*>(&from);
    if (::inet_ntop(AF_INET6, &address->sin6_addr, text, sizeof(text)) ==
        nullptr) {
      return receive_state::error;
    }
    source = text;
    link_local = ipv6_is_link_local(address->sin6_addr);
    return receive_state::datagram;
  }
  const auto* address = reinterpret_cast<const sockaddr_in*>(&from);
  if (::inet_ntop(AF_INET, &address->sin_addr, text, sizeof(text)) == nullptr) {
    return receive_state::error;
  }
  source = text;
  return receive_state::datagram;
}

}  // namespace molink
