#include "platform/net_addresses.h"

#include <algorithm>
#include <cstring>

#if defined(_WIN32)
// winsock2.h must come first: windows.h otherwise pulls the old winsock.h and
// sockaddr is defined twice.
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <winsock2.h>
#include <ws2tcpip.h>
#include <iphlpapi.h>
#else
#include <arpa/inet.h>
#include <ifaddrs.h>
#include <net/if.h>
#include <netinet/in.h>
#include <sys/socket.h>
#endif

namespace molink::platform {
namespace {

bool parse_ipv4(const std::string& text, unsigned char bytes[4]) {
  return ::inet_pton(AF_INET, text.c_str(), bytes) == 1;
}

bool parse_ipv6(const std::string& text, unsigned char bytes[16]) {
  return ::inet_pton(AF_INET6, text.c_str(), bytes) == 1;
}

/// Classify and append `bytes` in its canonical text form, so one address has
/// one spelling no matter how the OS handed it over.
void add_if_reachable(std::vector<std::string>& out, int family,
                      const void* bytes) {
  char formatted[INET6_ADDRSTRLEN] = {};
  const int size = family == AF_INET6 ? INET6_ADDRSTRLEN : INET_ADDRSTRLEN;
  if (::inet_ntop(family, bytes, formatted, size) == nullptr) return;
  const bool ok = family == AF_INET6 ? ipv6_reachable(formatted)
                                     : ipv4_reachable(formatted);
  if (ok) append_unique(out, formatted);
}

#if defined(_WIN32)
/// One address family from IP Helper. The caller gets whatever adapters are up;
/// the loopback adapter is skipped because every address it carries is
/// filtered anyway and walking it only costs a call.
std::vector<std::string> adapter_addresses(int family) {
  std::vector<std::string> out;
  ULONG size = 16 * 1024;
  std::vector<unsigned char> storage(size);
  auto* adapters = reinterpret_cast<IP_ADAPTER_ADDRESSES*>(storage.data());
  const ULONG flags = GAA_FLAG_SKIP_ANYCAST | GAA_FLAG_SKIP_MULTICAST |
                      GAA_FLAG_SKIP_DNS_SERVER;
  ULONG result =
      GetAdaptersAddresses(family, flags, nullptr, adapters, &size);
  if (result == ERROR_BUFFER_OVERFLOW) {
    storage.resize(size);
    adapters = reinterpret_cast<IP_ADAPTER_ADDRESSES*>(storage.data());
    result = GetAdaptersAddresses(family, flags, nullptr, adapters, &size);
  }
  if (result != NO_ERROR) return out;

  for (auto* adapter = adapters; adapter != nullptr; adapter = adapter->Next) {
    if (adapter->OperStatus != IfOperStatusUp) continue;
    if (adapter->IfType == IF_TYPE_SOFTWARE_LOOPBACK) continue;
    for (auto* unicast = adapter->FirstUnicastAddress; unicast != nullptr;
         unicast = unicast->Next) {
      const sockaddr* address = unicast->Address.lpSockaddr;
      if (address == nullptr || address->sa_family != family) continue;
      const void* bytes = nullptr;
      if (family == AF_INET) {
        const auto* v4 = reinterpret_cast<const sockaddr_in*>(address);
        bytes = &v4->sin_addr;
      } else {
        const auto* v6 = reinterpret_cast<const sockaddr_in6*>(address);
        bytes = &v6->sin6_addr;
      }
      add_if_reachable(out, family, bytes);
    }
  }
  return out;
}
#else
std::vector<std::string> interface_addresses(int family) {
  std::vector<std::string> out;
  struct ifaddrs* interfaces = nullptr;
  if (getifaddrs(&interfaces) != 0) return out;
  for (struct ifaddrs* item = interfaces; item != nullptr;
       item = item->ifa_next) {
    if (item->ifa_addr == nullptr) continue;
    if (item->ifa_addr->sa_family != family) continue;
    if (!(item->ifa_flags & IFF_UP) || (item->ifa_flags & IFF_LOOPBACK)) {
      continue;
    }
    // docker0 is a host-only bridge: its 172.17.0.1 is useless to a peer, and
    // it is the one interface name every distribution spells the same way.
    if (family == AF_INET && item->ifa_name != nullptr &&
        std::strcmp(item->ifa_name, "docker0") == 0) {
      continue;
    }
    const void* bytes = nullptr;
    if (family == AF_INET) {
      const auto* v4 = reinterpret_cast<const sockaddr_in*>(item->ifa_addr);
      bytes = &v4->sin_addr;
    } else {
      const auto* v6 = reinterpret_cast<const sockaddr_in6*>(item->ifa_addr);
      bytes = &v6->sin6_addr;
    }
    add_if_reachable(out, family, bytes);
  }
  freeifaddrs(interfaces);
  return out;
}
#endif

}  // namespace

bool ipv4_is_private(const std::string& text) {
  unsigned char bytes[4] = {};
  if (!parse_ipv4(text, bytes)) return false;
  return bytes[0] == 10 || (bytes[0] == 172 && (bytes[1] & 0xf0) == 16) ||
         (bytes[0] == 192 && bytes[1] == 168);
}

bool ipv4_reachable(const std::string& text) {
  unsigned char bytes[4] = {};
  if (!parse_ipv4(text, bytes)) return false;
  if (bytes[0] == 0 || bytes[0] == 127) return false;
  if (bytes[0] >= 224) return false;                     // multicast and above
  if (bytes[0] == 169 && bytes[1] == 254) return false;  // link-local (APIPA)
  return true;
}

bool ipv6_reachable(const std::string& text) {
  unsigned char bytes[16] = {};
  if (!parse_ipv6(text, bytes)) return false;
  bool leading_zero = true;
  for (int i = 0; i < 15; ++i) {
    if (bytes[i] != 0) {
      leading_zero = false;
      break;
    }
  }
  // :: and ::1 have nothing but zeros before the last byte.
  if (leading_zero && (bytes[15] == 0 || bytes[15] == 1)) return false;
  // ::ffff:a.b.c.d duplicates an IPv4 address the IPv4 list already carries.
  bool mapped_prefix = true;
  for (int i = 0; i < 10; ++i) {
    if (bytes[i] != 0) {
      mapped_prefix = false;
      break;
    }
  }
  if (mapped_prefix && bytes[10] == 0xff && bytes[11] == 0xff) return false;
  if (bytes[0] == 0xfe && (bytes[1] & 0xc0) == 0x80) return false;  // fe80::/10
  if (bytes[0] == 0xff) return false;                               // multicast
  return true;
}

bool interface_carries_multicast(bool up, bool multicast, bool loopback) {
  return up && multicast && !loopback;
}

std::vector<unsigned> multicast_interface_indexes() {
  std::vector<unsigned> out;
#if defined(_WIN32)
  ULONG size = 16 * 1024;
  std::vector<unsigned char> storage(size);
  auto* adapters = reinterpret_cast<IP_ADAPTER_ADDRESSES*>(storage.data());
  const ULONG flags = GAA_FLAG_SKIP_ANYCAST | GAA_FLAG_SKIP_MULTICAST |
                      GAA_FLAG_SKIP_DNS_SERVER;
  ULONG result = GetAdaptersAddresses(AF_INET6, flags, nullptr, adapters, &size);
  if (result == ERROR_BUFFER_OVERFLOW) {
    storage.resize(size);
    adapters = reinterpret_cast<IP_ADAPTER_ADDRESSES*>(storage.data());
    result = GetAdaptersAddresses(AF_INET6, flags, nullptr, adapters, &size);
  }
  if (result != NO_ERROR) return out;

  for (auto* adapter = adapters; adapter != nullptr; adapter = adapter->Next) {
    const bool up = adapter->OperStatus == IfOperStatusUp;
    const bool multicast = (adapter->Flags & IP_ADAPTER_NO_MULTICAST) == 0;
    const bool loopback = adapter->IfType == IF_TYPE_SOFTWARE_LOOPBACK;
    if (!interface_carries_multicast(up, multicast, loopback)) continue;
    // A link-local group join wants the IPv6 index; 0 means the stack has not
    // assigned one, which cannot be joined.
    if (adapter->Ipv6IfIndex == 0) continue;
    if (std::find(out.begin(), out.end(), adapter->Ipv6IfIndex) == out.end()) {
      out.push_back(adapter->Ipv6IfIndex);
    }
  }
#else
  struct ifaddrs* interfaces = nullptr;
  if (getifaddrs(&interfaces) != 0) return out;
  for (struct ifaddrs* item = interfaces; item != nullptr;
       item = item->ifa_next) {
    if (item->ifa_addr == nullptr || item->ifa_name == nullptr) continue;
    const bool up = (item->ifa_flags & IFF_UP) != 0;
    const bool multicast = (item->ifa_flags & IFF_MULTICAST) != 0;
    const bool loopback = (item->ifa_flags & IFF_LOOPBACK) != 0;
    if (!interface_carries_multicast(up, multicast, loopback)) continue;
    // getifaddrs reports one entry per address, so the same index shows up
    // several times; the join only needs it once.
    const unsigned index = ::if_nametoindex(item->ifa_name);
    if (index == 0) continue;
    if (std::find(out.begin(), out.end(), index) == out.end()) {
      out.push_back(index);
    }
  }
  freeifaddrs(interfaces);
#endif
  return out;
}

void append_unique(std::vector<std::string>& addresses,
                   const std::string& text) {
  if (text.empty()) return;
  if (std::find(addresses.begin(), addresses.end(), text) != addresses.end()) {
    return;
  }
  addresses.push_back(text);
}

void sort_private_first(std::vector<std::string>& addresses) {
  std::stable_sort(addresses.begin(), addresses.end(),
                   [](const std::string& a, const std::string& b) {
                     return ipv4_is_private(a) && !ipv4_is_private(b);
                   });
}

std::vector<std::string> local_ipv6_addresses() {
#if defined(_WIN32)
  return adapter_addresses(AF_INET6);
#else
  return interface_addresses(AF_INET6);
#endif
}

std::vector<std::string> local_ipv4_addresses() {
#if defined(_WIN32)
  std::vector<std::string> out = adapter_addresses(AF_INET);
#else
  std::vector<std::string> out = interface_addresses(AF_INET);
#endif
  sort_private_first(out);
  return out;
}

}  // namespace molink::platform
