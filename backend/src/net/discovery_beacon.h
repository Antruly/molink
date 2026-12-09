#pragma once

#include <string>
#include <string_view>
#include <vector>

namespace molink {

/// One `MOLINK_DISCOVERY` beacon as it travels on the wire.
struct discovery_beacon {
  std::string device_id;
  std::string name;
  std::string platform;
  int port = 0;
  /// IPv6 addresses the sender says a peer can dial.
  ///
  /// A beacon that arrives over a link-local multicast group has a source
  /// address carrying the interface it came in on, which the receiver cannot
  /// reuse; the payload names the sender's global/ULA addresses instead. Hosts
  /// that predate this field ignore it, and a receiver that gets none still has
  /// the IPv4 path.
  std::vector<std::string> ipv6;
};

/// Serialises one beacon. The magic and version fields are fixed here so a
/// sender cannot drift from the parser.
std::string discovery_beacon_text(const discovery_beacon& beacon);

/// Parses one datagram body. False for anything that is not this protocol: a
/// different magic or version, an empty device id, a port outside 1..65535, or
/// a body that is not a JSON object. Unknown fields are ignored, so a newer
/// sender adds fields without this host dropping its beacon; unusable entries
/// in `ipv6` (loopback, link-local, IPv4-mapped, multicast, malformed) are
/// dropped rather than rejecting the beacon.
bool discovery_beacon_parse(std::string_view text, discovery_beacon& out);

/// True when a beacon heard over `incoming` should replace the address stored
/// for a device last heard over `existing` (`"ipv4"` / `"ipv6"`).
///
/// A device reachable over both families is one row in the device list, and
/// IPv4 wins: it is the address the list has always used on a LAN and flipping
/// between families on every beacon would make the entry jitter. The caller
/// refreshes `last_seen` either way, so the device still looks alive.
bool discovery_family_wins(const std::string& existing,
                           const std::string& incoming);

}  // namespace molink
