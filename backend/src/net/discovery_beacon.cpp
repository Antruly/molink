#include "net/discovery_beacon.h"

#include <nlohmann/json.hpp>

#include "platform/net_addresses.h"

namespace molink {
namespace {

constexpr const char* kMagic = "MOLINK_DISCOVERY";
constexpr int kBeaconVersion = 1;

}  // namespace

std::string discovery_beacon_text(const discovery_beacon& beacon) {
  nlohmann::json body;
  body["magic"] = kMagic;
  body["version"] = kBeaconVersion;
  body["device_id"] = beacon.device_id;
  body["name"] = beacon.name;
  body["platform"] = beacon.platform;
  body["port"] = beacon.port;
  body["protocol"] = 1;
  if (!beacon.ipv6.empty()) body["ipv6"] = beacon.ipv6;
  return body.dump();
}

bool discovery_beacon_parse(std::string_view text, discovery_beacon& out) {
  const auto parsed =
      nlohmann::json::parse(text.begin(), text.end(), nullptr, false);
  if (parsed.is_discarded() || !parsed.is_object()) return false;
  if (parsed.value("magic", "") != kMagic) return false;
  if (parsed.value("version", 0) != kBeaconVersion) return false;

  discovery_beacon beacon;
  beacon.device_id = parsed.value("device_id", "");
  beacon.name = parsed.value("name", std::string());
  beacon.platform = parsed.value("platform", std::string());
  beacon.port = parsed.value("port", 0);
  if (beacon.device_id.empty()) return false;
  if (beacon.port <= 0 || beacon.port > 65535) return false;

  const auto addresses = parsed.find("ipv6");
  if (addresses != parsed.end() && addresses->is_array()) {
    for (const auto& entry : *addresses) {
      if (!entry.is_string()) continue;
      const std::string address = entry.get<std::string>();
      // Only an address a peer can dial is worth carrying forward; the sender
      // may have listed its loopback or a link-local address by mistake.
      if (!platform::ipv6_reachable(address)) continue;
      bool duplicate = false;
      for (const std::string& seen : beacon.ipv6) {
        if (seen == address) duplicate = true;
      }
      if (!duplicate) beacon.ipv6.push_back(address);
    }
  }

  out = std::move(beacon);
  return true;
}

bool discovery_family_wins(const std::string& existing,
                           const std::string& incoming) {
  return incoming == "ipv4" || incoming == existing;
}

}  // namespace molink
