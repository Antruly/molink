// LAN discovery: the beacon payload, the address-family policy, the interface
// rule, and (when the host has a multicast-capable interface) two real channels
// exchanging a datagram.
#include <chrono>
#include <cstdio>
#include <cstring>
#include <memory>
#include <string>
#include <thread>
#include <vector>

#include "auth_state.h"
#include "discovery.h"
#include "net/discovery_beacon.h"
#include "net/discovery_channel.h"
#include "platform/net_addresses.h"
#include "settings.h"

namespace {

using namespace molink;

int checks = 0;
int failures = 0;

void expect(bool value, const char* description) {
  ++checks;
  if (value) return;
  ++failures;
  std::fprintf(stderr, "FAIL: %s\n", description);
}

discovery_beacon sample() {
  discovery_beacon beacon;
  beacon.device_id = "dev-a";
  beacon.name = "工作机";
  beacon.platform = "linux";
  beacon.port = 28418;
  beacon.ipv6 = {"240e:370:501:9e21::5", "fd00::7"};
  return beacon;
}

void test_roundtrip() {
  const discovery_beacon sent = sample();
  discovery_beacon read;
  expect(discovery_beacon_parse(discovery_beacon_text(sent), read),
         "a beacon this build wrote parses");
  expect(read.device_id == sent.device_id, "device id survives");
  expect(read.name == sent.name, "name survives");
  expect(read.platform == sent.platform, "platform survives");
  expect(read.port == sent.port, "port survives");
  expect(read.ipv6 == sent.ipv6, "both dialable IPv6 addresses survive");

  discovery_beacon bare = sent;
  bare.ipv6.clear();
  const std::string text = discovery_beacon_text(bare);
  expect(text.find("ipv6") == std::string::npos,
         "an IPv4-only host does not advertise an empty list");
  expect(discovery_beacon_parse(text, read), "beacon without ipv6 still parses");
  expect(read.ipv6.empty(), "no addresses read from a beacon without them");
}

void test_rejects() {
  const std::string good = discovery_beacon_text(sample());
  discovery_beacon read;

  expect(!discovery_beacon_parse("", read), "empty body is not a beacon");
  expect(!discovery_beacon_parse("not json", read), "garbage is not a beacon");
  expect(!discovery_beacon_parse("[1,2,3]", read), "an array is not a beacon");
  expect(!discovery_beacon_parse(R"({"magic":"OTHER","version":1,)"
                                 R"("device_id":"d","port":1})",
                                 read),
         "a foreign magic is rejected");
  expect(!discovery_beacon_parse(R"({"magic":"MOLINK_DISCOVERY","version":2,)"
                                 R"("device_id":"d","port":1})",
                                 read),
         "a future version is rejected rather than half-read");
  expect(!discovery_beacon_parse(R"({"magic":"MOLINK_DISCOVERY","version":1,)"
                                 R"("device_id":"","port":1})",
                                 read),
         "a beacon without a device id is rejected");
  expect(!discovery_beacon_parse(R"({"magic":"MOLINK_DISCOVERY","version":1,)"
                                 R"("device_id":"d","port":0})",
                                 read),
         "port 0 is rejected");
  expect(!discovery_beacon_parse(R"({"magic":"MOLINK_DISCOVERY","version":1,)"
                                 R"("device_id":"d","port":70000})",
                                 read),
         "a port above 65535 is rejected");

  // Unknown fields are how this protocol grows: the older side must ignore them.
  expect(discovery_beacon_parse(
             R"({"magic":"MOLINK_DISCOVERY","version":1,"device_id":"d",)"
             R"("port":28418,"name":"n","future":{"a":1},"extra":[1,2]})",
             read),
         "unknown fields are ignored");
  expect(read.device_id == "d" && read.port == 28418, "known fields still read");
}

void test_address_filter() {
  discovery_beacon read;
  discovery_beacon_parse(
      R"({"magic":"MOLINK_DISCOVERY","version":1,"device_id":"d",)"
      R"("port":1,"ipv6":["240e:370:501:9e21::5","fe80::1","::1","::",)"
      R"("::ffff:192.168.2.9","ff02::1","nonsense","240e:370:501:9e21::5"]})",
      read);
  expect(read.ipv6.size() == 1, "only the dialable address is kept");
  expect(read.ipv6.size() == 1 && read.ipv6[0] == "240e:370:501:9e21::5",
         "the global address is the one kept");

  discovery_beacon_parse(R"({"magic":"MOLINK_DISCOVERY","version":1,)"
                        R"("device_id":"d","port":1,"ipv6":"240e::5"})",
                        read);
  expect(read.ipv6.empty(), "a non-array ipv6 field is ignored, not fatal");
}

void test_family_policy() {
  expect(discovery_family_wins("ipv4", "ipv4"), "a v4 beacon refreshes v4");
  expect(discovery_family_wins("ipv6", "ipv6"), "a v6 beacon refreshes v6");
  expect(discovery_family_wins("ipv6", "ipv4"),
         "IPv4 takes over from an entry first heard over IPv6");
  expect(!discovery_family_wins("ipv4", "ipv6"),
         "IPv6 does not overwrite a fresh IPv4 address");
}

void test_interface_rule() {
  expect(platform::interface_carries_multicast(true, true, false),
         "an up multicast interface carries beacons");
  expect(!platform::interface_carries_multicast(false, true, false),
         "a down interface does not");
  expect(!platform::interface_carries_multicast(true, false, false),
         "an interface without multicast does not");
  expect(!platform::interface_carries_multicast(true, true, true),
         "loopback does not");
}

/// One real channel sending to another, on the loopback-visible group. Returns
/// false and prints a note when this host has no usable interface, so a CI
/// container without multicast does not fail the build.
bool exchange_over(int family, const char* group, const char* label) {
  std::string note;
  // Port 0 on both sides: the test must not collide with a running host that
  // already holds the beacon port.
  auto sender = discovery_channel::open(family, 0, group, &note);
  if (!sender) {
    std::printf("%s: skipped (%s)\n", label, note.c_str());
    return false;
  }
  note.clear();
  auto receiver = discovery_channel::open(family, 0, group, &note);
  if (!receiver) {
    std::printf("%s: skipped (%s)\n", label, note.c_str());
    return false;
  }
  std::printf("%s: interfaces=%zu local_port=%u\n", label,
              receiver->interface_count(), receiver->local_port());

  discovery_beacon out = sample();
  out.device_id = label;
  const std::string body = discovery_beacon_text(out);

  for (int attempt = 0; attempt < 3; ++attempt) {
    sender->send(body, receiver->local_port());
    for (int read = 0; read < 6; ++read) {
      std::string received;
      std::string source;
      bool link_local = false;
      const auto state = receiver->receive(received, source, link_local);
      if (state == discovery_channel::receive_state::idle) continue;
      expect(state == discovery_channel::receive_state::datagram,
             "the receiving channel reports a datagram");
      if (received != body) continue;
      discovery_beacon read_back;
      expect(discovery_beacon_parse(received, read_back),
             "the received datagram parses");
      expect(read_back.device_id == label, "the device id travelled intact");
      expect(!source.empty(), "the source address is reported");
      if (family == AF_INET6) {
        expect(source.find(':') != std::string::npos,
               "a v6 channel reports a v6 source");
      } else {
        expect(source.find('.') != std::string::npos,
               "a v4 channel reports a v4 source");
      }
      return true;
    }
  }
  expect(false, "the beacon did not reach the second channel");
  return true;
}

void test_live_channels() {
  exchange_over(AF_INET, discovery_service::kGroup, "ipv4");
  exchange_over(AF_INET6, discovery_service::kGroup6, "ipv6");
}

/// The whole service, not just a socket: a real beacon from a peer process has
/// to end up in `peers()` with the address family that delivered it.
void test_service_end_to_end() {
  app_settings settings;
  settings.allow_remote_access = true;
  settings.discovery_enabled = true;
  settings.device_name = "test-host";
  auto auth = std::make_shared<auth_state>(settings);

  // Port 0: a running host on this machine already holds the beacon port.
  discovery_service service(auth, "host-under-test", 28418, 0);
  service.set_enabled(true);
  if (!service.running() || service.beacon_port() == 0) {
    std::printf("service: skipped (no channel)\n");
    return;
  }
  const uint16_t port = service.beacon_port();
  std::printf("service: beacon_port=%u peers=%zu\n", port,
              service.peers().size());

  auto probe = [&](int family, const char* group, const char* device,
                   const std::string& address,
                   const char* want_family) -> bool {
    std::string note;
    auto channel = discovery_channel::open(family, 0, group, &note);
    if (!channel) {
      std::printf("service/%s: skipped (%s)\n", device, note.c_str());
      return false;
    }
    discovery_beacon beacon;
    beacon.device_id = device;
    beacon.name = device;
    beacon.platform = "linux";
    beacon.port = 28418;
    if (!address.empty()) beacon.ipv6 = {address};
    const std::string body = discovery_beacon_text(beacon);
    // A peer's beacon repeats every 2 s, so the service may take a full
    // interval to notice the first one; poll for a little longer than that.
    for (int attempt = 0; attempt < 3; ++attempt) {
      channel->send(body, port);
      for (int wait = 0; wait < 20; ++wait) {
        for (const discovered_peer& peer : service.peers()) {
          if (peer.device_id == device && peer.family == want_family) {
            return true;
          }
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
      }
    }
    return false;
  };

  const std::string v6_address = platform::local_ipv6_addresses().empty()
                                     ? std::string("240e:370:501:9e21::5")
                                     : platform::local_ipv6_addresses().front();

  if (probe(AF_INET6, discovery_service::kGroup6, "probe-v6", v6_address,
            "ipv6")) {
    bool found = false;
    for (const discovered_peer& peer : service.peers()) {
      if (peer.device_id != "probe-v6") continue;
      found = true;
      expect(peer.family == "ipv6", "the v6 beacon is recorded as ipv6");
      expect(peer.host == v6_address,
             "the address comes from the payload, not the link-local source");
      expect(peer.port == 28418, "the peer's web port is carried over");
    }
    expect(found, "the v6 peer is listed");
  }

  if (probe(AF_INET, discovery_service::kGroup, "probe-v4", std::string(),
            "ipv4")) {
    for (const discovered_peer& peer : service.peers()) {
      if (peer.device_id != "probe-v4") continue;
      expect(peer.family == "ipv4", "the v4 beacon is recorded as ipv4");
      expect(peer.host.find('.') != std::string::npos,
             "the v4 address is the datagram's source");
    }
  }

  // One device heard on both families stays one row, and IPv4 owns it.
  if (probe(AF_INET6, discovery_service::kGroup6, "probe-both", v6_address,
            "ipv6")) {
    if (probe(AF_INET, discovery_service::kGroup, "probe-both", v6_address,
              "ipv4")) {
      int rows = 0;
      for (const discovered_peer& peer : service.peers()) {
        if (peer.device_id != "probe-both") continue;
        ++rows;
        expect(peer.family == "ipv4",
               "an IPv4 beacon takes the entry over from IPv6");
        expect(peer.host.find('.') != std::string::npos,
               "the row now carries the IPv4 address");
      }
      expect(rows == 1, "a device seen twice is one row");
    }
  }

  service.set_enabled(false);
  expect(!service.running(), "disabling the service stops the loop");
}

/// `--emit6 <device id>` sends three beacons on the IPv6 group and exits; it is
/// how a live host is checked end to end without a second machine.
int emit6(const char* device_id) {
  std::string note;
  // Ephemeral bind port: the point is to be heard by a running host that holds
  // the beacon port, not to join it.
  auto channel =
      discovery_channel::open(AF_INET6, 0, discovery_service::kGroup6, &note);
  if (!channel) {
    std::printf("emit6: cannot open a v6 channel: %s\n", note.c_str());
    return 2;
  }
  discovery_beacon beacon;
  beacon.device_id = device_id;
  beacon.name = "probe";
  beacon.platform = "linux";
  beacon.port = 28418;
  beacon.ipv6 = platform::local_ipv6_addresses();
  const std::string body = discovery_beacon_text(beacon);
  std::printf("emit6: group=%s interfaces=%zu addrs=%zu\n",
              discovery_service::kGroup6, channel->interface_count(),
              beacon.ipv6.size());
  for (const std::string& address : beacon.ipv6) {
    std::printf("emit6: advertised=%s\n", address.c_str());
  }
  for (int i = 0; i < 3; ++i) {
    channel->send(body, discovery_service::kPort);
    std::printf("emit6: sent %d bytes (%d/3)\n", static_cast<int>(body.size()),
                i + 1);
  }
  return 0;
}

}  // namespace

int main(int argc, char** argv) {
  if (argc >= 3 && std::strcmp(argv[1], "--emit6") == 0) {
    return emit6(argv[2]);
  }
  test_roundtrip();
  test_rejects();
  test_address_filter();
  test_family_policy();
  test_interface_rule();
  test_live_channels();
  test_service_end_to_end();
  if (failures == 0) {
    std::printf("discovery_beacon: %d checks passed\n", checks);
    return 0;
  }
  std::fprintf(stderr, "discovery_beacon: %d/%d checks failed\n", failures,
               checks);
  return 1;
}
