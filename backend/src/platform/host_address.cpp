#include "platform/host_address.h"

#include <memory>
#include <string>

#include "platform/socket.h"

namespace molink::platform {
namespace {

struct addrinfo_deleter {
  void operator()(addrinfo* value) const { ::freeaddrinfo(value); }
};

using addrinfo_ptr = std::unique_ptr<addrinfo, addrinfo_deleter>;

/// Render an IPv4 or IPv6 sockaddr as text; empty for any other family.
std::string numeric_from(const sockaddr* address) {
  char text[INET6_ADDRSTRLEN] = {};
  if (address->sa_family == AF_INET) {
    const auto* v4 = reinterpret_cast<const sockaddr_in*>(address);
    if (::inet_ntop(AF_INET, &v4->sin_addr, text, sizeof(text)) != nullptr) {
      return text;
    }
  } else if (address->sa_family == AF_INET6) {
    const auto* v6 = reinterpret_cast<const sockaddr_in6*>(address);
    if (::inet_ntop(AF_INET6, &v6->sin6_addr, text, sizeof(text)) != nullptr) {
      return text;
    }
  }
  return std::string();
}

}  // namespace

bool resolve_numeric_host(const std::string& host, std::string& out) {
  out.clear();
  if (host.empty() || !socket_system_ready()) return false;

  addrinfo hints{};
  hints.ai_family = AF_UNSPEC;
  hints.ai_socktype = SOCK_STREAM;
  addrinfo* resolved = nullptr;
  if (::getaddrinfo(host.c_str(), nullptr, &hints, &resolved) != 0 ||
      resolved == nullptr) {
    return false;
  }
  addrinfo_ptr guard(resolved);

  const std::string text = numeric_from(resolved->ai_addr);
  if (text.empty()) return false;
  out = text;
  return true;
}

std::string route_local_address(const std::string& host, uint16_t port) {
  if (host.empty() || !socket_system_ready()) return std::string();

  addrinfo hints{};
  hints.ai_family = AF_UNSPEC;
  hints.ai_socktype = SOCK_DGRAM;
  addrinfo* resolved = nullptr;
  const std::string service = std::to_string(port);
  if (::getaddrinfo(host.c_str(), service.c_str(), &hints, &resolved) != 0 ||
      resolved == nullptr) {
    return std::string();
  }
  addrinfo_ptr guard(resolved);

  for (addrinfo* candidate = resolved; candidate != nullptr;
       candidate = candidate->ai_next) {
    const socket_handle fd = ::socket(candidate->ai_family,
                                      candidate->ai_socktype,
                                      candidate->ai_protocol);
    if (fd == invalid_socket) continue;
    if (::connect(fd, candidate->ai_addr,
                  static_cast<socket_length>(candidate->ai_addrlen)) == 0) {
      sockaddr_storage local{};
      socket_length length = sizeof(local);
      std::string text;
      if (::getsockname(fd, reinterpret_cast<sockaddr*>(&local), &length) == 0) {
        text = numeric_from(reinterpret_cast<const sockaddr*>(&local));
      }
      close_socket(fd);
      return text;
    }
    close_socket(fd);
  }
  return std::string();
}

}  // namespace molink::platform
