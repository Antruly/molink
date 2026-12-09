#pragma once

#include <atomic>
#include <cstdint>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "auth_state.h"
#include "net/discovery_channel.h"

namespace molink {

struct discovered_peer {
  std::string device_id;
  std::string name;
  std::string platform;
  std::string host;
  int port = 0;
  /// Which beacon carried the address: "ipv4" or "ipv6".
  std::string family = "ipv4";
  uint64_t last_seen_ms = 0;
};

/// UDP multicast beacon for the local LAN, over both address families. Off by
/// default; only starts when both allow_remote_access and discovery_enabled are
/// on. Beacons contain the device id, name, web port and this host's dialable
/// IPv6 addresses — never a token.
///
/// IPv6 runs alongside IPv4 because IPv4 multicast is the first thing a filtered
/// LAN or a v6-only network drops, and because a global IPv6 address stays
/// dialable when NAT leaves the IPv4 one unreachable.
class discovery_service {
 public:
  static constexpr int kPort = 28423;
  static constexpr const char* kGroup = "239.255.42.99";
  /// Transient, link-local scope. Not ff02::1: the all-nodes group would hand
  /// our beacon to every IPv6 host on the link, including hosts that do not run
  /// this program.
  static constexpr const char* kGroup6 = "ff12::6d6c";

  /// `beacon_port` is 0 in a test that wants the stack to pick one (and then
  /// reads `beacon_port()`); every caller in the product leaves it alone.
  discovery_service(std::shared_ptr<auth_state> auth, std::string device_id,
                    int web_port, uint16_t beacon_port = kPort);
  ~discovery_service();

  discovery_service(const discovery_service&) = delete;
  discovery_service& operator=(const discovery_service&) = delete;

  void set_web_port(int port);
  void set_enabled(bool enabled);
  bool running() const { return running_.load(); }
  std::vector<discovered_peer> peers() const;
  /// Port the beacon sockets actually bound to; 0 before the service starts.
  uint16_t beacon_port() const;

 private:
  void run();
  void send_beacon();
  void receive_from(discovery_channel* channel);
  void close_channels();

  std::shared_ptr<auth_state> auth_;
  std::string device_id_;
  std::atomic<int> web_port_{0};
  uint16_t beacon_port_ = kPort;

  mutable std::mutex peers_mutex_;
  std::map<std::string, discovered_peer> peers_;

  std::mutex lifecycle_mutex_;
  std::atomic<bool> running_{false};
  std::thread thread_;
  std::unique_ptr<discovery_channel> channel_v4_;
  std::unique_ptr<discovery_channel> channel_v6_;
};

}  // namespace molink
