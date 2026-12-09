#include "discovery.h"

#include <chrono>
#include <string>
#include <vector>

#include "diag_log.h"
#include "identity.h"
#include "net/discovery_beacon.h"
#include "platform/net_addresses.h"
#include "util.h"

namespace molink {
namespace {

constexpr uint64_t kBeaconIntervalMs = 2000;
constexpr uint64_t kPeerExpiryMs = 6000;

const char* family_name(int family) {
  return family == AF_INET6 ? "ipv6" : "ipv4";
}

}  // namespace

discovery_service::discovery_service(std::shared_ptr<auth_state> auth,
                                     std::string device_id, int web_port,
                                     uint16_t beacon_port)
    : auth_(std::move(auth)),
      device_id_(std::move(device_id)),
      web_port_(web_port),
      beacon_port_(beacon_port) {
  platform::socket_system_ready();
}

discovery_service::~discovery_service() { set_enabled(false); }

void discovery_service::set_web_port(int port) { web_port_.store(port); }

void discovery_service::set_enabled(bool enabled) {
  std::lock_guard<std::mutex> lifecycle(lifecycle_mutex_);
  if (!enabled) {
    if (!running_.exchange(false)) return;
    if (thread_.joinable()) thread_.join();
    close_channels();
    return;
  }
  if (running_.load()) return;
  if (!auth_) return;
  const app_settings settings = auth_->settings();
  if (!settings.allow_remote_access || !settings.discovery_enabled) return;

  std::string note_v4;
  std::string note_v6;
  channel_v4_ = discovery_channel::open(AF_INET, beacon_port_, kGroup, &note_v4);
  // Both sockets share one port, so a peer that hears either beacon dials the
  // same number. With beacon_port_ 0 the v4 bind is what picks it.
  const uint16_t shared_port =
      channel_v4_ ? channel_v4_->local_port() : beacon_port_;
  // IPv6 is additive and independent: a host whose stack refuses the IPv4 bind
  // (another instance already holding the port, a filtered LAN) can still be
  // discovered over IPv6, and vice versa.
  channel_v6_ = discovery_channel::open(AF_INET6, shared_port, kGroup6, &note_v6);
  if (!channel_v4_ && !channel_v6_) {
    diag().log(diag_level::warn, "discovery.error", std::string(),
               {{"ipv4", note_v4}, {"ipv6", note_v6}});
    return;
  }

  diag().log(diag_level::info, "discovery.start", std::string(),
             {{"group", channel_v4_ ? kGroup : std::string("off")},
              {"group6", channel_v6_ ? kGroup6 : std::string("off")},
              {"ipv6_interfaces",
               std::to_string(channel_v6_ ? channel_v6_->interface_count() : 0)},
              {"ipv4_note", note_v4},
              {"ipv6_note", note_v6}});

  running_.store(true);
  thread_ = std::thread([this] { run(); });
}

void discovery_service::close_channels() {
  channel_v6_.reset();
  channel_v4_.reset();
}

uint16_t discovery_service::beacon_port() const {
  if (channel_v4_) return channel_v4_->local_port();
  if (channel_v6_) return channel_v6_->local_port();
  return 0;
}

void discovery_service::send_beacon() {
  discovery_beacon beacon;
  beacon.device_id = device_id_;
  beacon.name = auth_ ? auth_->settings().device_name : device_id_;
  beacon.platform = device_platform();
  beacon.port = web_port_.load();
  // Carried in the payload so a peer that only hears the link-local v6 beacon
  // still learns an address it can dial.
  beacon.ipv6 = platform::local_ipv6_addresses();

  const std::string body = discovery_beacon_text(beacon);
  // Addressed to each channel's own port: production binds the shared beacon
  // port on both, while a test lets the stack choose and the two differ.
  if (channel_v4_) channel_v4_->send(body, channel_v4_->local_port());
  if (channel_v6_) channel_v6_->send(body, channel_v6_->local_port());
}

void discovery_service::receive_from(discovery_channel* channel) {
  if (channel == nullptr) return;

  std::string body;
  std::string source;
  bool link_local = false;
  const auto state = channel->receive(body, source, link_local);
  if (state == discovery_channel::receive_state::idle) return;
  if (state == discovery_channel::receive_state::error) {
    // The socket is gone; stop the loop instead of spinning on it.
    running_.store(false);
    return;
  }

  discovery_beacon beacon;
  if (!discovery_beacon_parse(body, beacon)) return;
  if (beacon.device_id == device_id_) return;

  const std::string family = family_name(channel->family());
  std::string host;
  if (channel->family() == AF_INET6) {
    // The packet's own source on a link-local group is an fe80:: address with
    // a scope the receiver cannot reuse, so the payload names the address.
    if (beacon.ipv6.empty()) return;
    host = beacon.ipv6.front();
  } else {
    host = source;
  }

  const uint64_t now = now_ms();
  bool announce = false;
  {
    std::lock_guard<std::mutex> lock(peers_mutex_);
    auto it = peers_.find(beacon.device_id);
    if (it == peers_.end()) {
      discovered_peer peer;
      peer.device_id = beacon.device_id;
      peer.name = beacon.name;
      peer.platform = beacon.platform;
      peer.host = host;
      peer.port = beacon.port;
      peer.family = family;
      peer.last_seen_ms = now;
      peers_[peer.device_id] = std::move(peer);
      announce = true;
    } else {
      it->second.last_seen_ms = now;
      if (discovery_family_wins(it->second.family, family) &&
          (it->second.host != host || it->second.family != family ||
           it->second.port != beacon.port)) {
        it->second.name = beacon.name;
        it->second.platform = beacon.platform;
        it->second.host = host;
        it->second.port = beacon.port;
        it->second.family = family;
        announce = true;
      }
    }
  }

  if (announce) {
    // Only on a new device or a new address: the beacon repeats every 2 s and a
    // line per beacon would bury the rest of the timeline.
    diag().log(diag_level::info, "discovery.peer", std::string(),
               {{"device", beacon.device_id},
                {"host", host},
                {"port", std::to_string(beacon.port)},
                {"family", family}});
  }
}

void discovery_service::run() {
  auto last_beacon = std::chrono::steady_clock::now() -
                     std::chrono::milliseconds(kBeaconIntervalMs);

  while (running_.load()) {
    const auto now = std::chrono::steady_clock::now();
    if (now - last_beacon >= std::chrono::milliseconds(kBeaconIntervalMs)) {
      last_beacon = now;
      send_beacon();
    }

    receive_from(channel_v4_.get());
    receive_from(channel_v6_.get());

    const uint64_t now_ms_value = now_ms();
    std::lock_guard<std::mutex> lock(peers_mutex_);
    for (auto it = peers_.begin(); it != peers_.end();) {
      if (now_ms_value > it->second.last_seen_ms &&
          now_ms_value - it->second.last_seen_ms > kPeerExpiryMs) {
        it = peers_.erase(it);
      } else {
        ++it;
      }
    }
  }
}

std::vector<discovered_peer> discovery_service::peers() const {
  const uint64_t now = now_ms();
  std::lock_guard<std::mutex> lock(peers_mutex_);
  std::vector<discovered_peer> out;
  out.reserve(peers_.size());
  for (const auto& entry : peers_) {
    const discovered_peer& peer = entry.second;
    if (now > peer.last_seen_ms && now - peer.last_seen_ms > kPeerExpiryMs) {
      continue;
    }
    out.push_back(peer);
  }
  return out;
}

}  // namespace molink
