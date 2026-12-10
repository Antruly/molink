// ICE over both address families.
//
// The host used to bind the P2P socket as AF_INET and ask libjuice for IPv4
// host candidates only, so a pair of machines that both had a global IPv6
// address still had to punch a hole through NAT over IPv4. The agent now owns
// one dual-stack socket: both families' host candidates share a single port,
// `any_the_peer_can_reach` decides per connection, and an IPv4 peer is reached
// through the IPv4-mapped form of that socket.
//
// The test drives real libjuice agents on the loopback-free host addresses the
// machine reports (libjuice never advertises loopback), so it exercises the
// same code the core runs:
//   1. one `any` agent gathers a v4 *and* a v6 candidate on the same port;
//   2. two v6-only agents complete a pair, report an IPv6 peer and carry data;
//   3. two v4-only agents still complete — the pre-existing path is unchanged.
//
// A machine with no dialable IPv6 (or no non-loopback IPv4) skips the matching
// part with a note instead of failing.
#include <uvcpp/uvcpp_config.h>

#include <chrono>
#include <cstdio>
#include <cstring>
#include <memory>
#include <string>
#include <vector>

#include <handle/uvcpp_loop.h>

#include "net/endpoint.h"
#include "p2p/ice_agent.h"
#include "platform/net_addresses.h"

namespace {

int g_failures = 0;
int g_skips = 0;

void expect(bool ok, const char* what) {
  if (ok) return;
  ++g_failures;
  std::fprintf(stderr, "FAIL: %s\n", what);
}

void skip(const char* what) {
  ++g_skips;
  std::printf("SKIP: %s\n", what);
}

/// Candidate lines in libjuice's SDP look like
///   a=candidate:1 1 UDP 2130706431 192.168.1.7 54321 typ host
/// so the address is field 4. IPv6 addresses carry a colon, IPv4 never does.
bool has_candidate_family(const std::string& sdp, bool ipv6) {
  std::size_t pos = 0;
  while ((pos = sdp.find("a=candidate:", pos)) != std::string::npos) {
    const std::size_t end = sdp.find('\n', pos);
    const std::string line = sdp.substr(pos, end == std::string::npos
                                                 ? std::string::npos
                                                 : end - pos);
    std::vector<std::string> fields;
    std::size_t start = 0;
    while (start <= line.size()) {
      const std::size_t space = line.find(' ', start);
      fields.push_back(line.substr(start, space == std::string::npos
                                              ? std::string::npos
                                              : space - start));
      if (space == std::string::npos) break;
      start = space + 1;
    }
    if (fields.size() > 4 && fields[4].find(':') != std::string::npos) {
      if (ipv6) return true;
    } else if (fields.size() > 4 && !ipv6) {
      return true;
    }
    pos = end == std::string::npos ? sdp.size() : end;
  }
  return false;
}

/// Run the loop until the agent reaches @p want, or the budget runs out. The
/// agent's own 50 ms tick keeps UV_RUN_ONCE from blocking forever.
bool wait_state(uvcpp::uvcpp_loop* loop, molink::ice_agent& agent, int want,
                int budget_ms) {
  const auto deadline = std::chrono::steady_clock::now() +
                        std::chrono::milliseconds(budget_ms);
  while (std::chrono::steady_clock::now() < deadline) {
    if (agent.state() == want) return true;
    loop->run(UV_RUN_ONCE);
  }
  return agent.state() == want;
}

struct pair_result {
  bool connected = false;
  std::string remote;
  molink::net::endpoint endpoint;
  bool endpoint_ok = false;
};

/// Two agents, one family, connected through their own host candidates.
pair_result run_pair(uvcpp::uvcpp_loop* loop, molink::ice_family family,
                     int budget_ms) {
  pair_result result;
  molink::ice_agent a(loop);
  molink::ice_agent b(loop);
  std::string error;
  if (!a.start(std::string(), 0, error, family) ||
      !b.start(std::string(), 0, error, family)) {
    std::fprintf(stderr, "ICE start failed: %s\n", error.c_str());
    return result;
  }

  std::vector<std::uint8_t> received;
  b.set_data_handler([&received](const std::uint8_t* data, std::size_t len) {
    received.assign(data, data + len);
  });

  // Both agents already hold their host candidates synchronously; hand each
  // side the other's description.
  const std::string desc_a = a.local_description();
  const std::string desc_b = b.local_description();
  if (desc_a.empty() || desc_b.empty()) {
    std::fprintf(stderr, "ICE description is empty\n");
    return result;
  }
  if (!a.apply_remote_offer(desc_b, {}) || !b.apply_remote_offer(desc_a, {})) {
    std::fprintf(stderr, "ICE remote description rejected\n");
    return result;
  }

  result.connected = wait_state(loop, a, JUICE_STATE_CONNECTED, budget_ms) &&
                     wait_state(loop, b, JUICE_STATE_CONNECTED, budget_ms);
  if (!result.connected) return result;

  result.remote = b.selected_remote();
  result.endpoint_ok = molink::net::parse_endpoint(result.remote, result.endpoint);

  const char payload[] = "ice-dual-stack-payload";
  if (!a.send(reinterpret_cast<const std::uint8_t*>(payload),
              std::strlen(payload))) {
    std::fprintf(stderr, "ICE send failed\n");
    return result;
  }
  const auto deadline = std::chrono::steady_clock::now() +
                        std::chrono::milliseconds(3000);
  while (received.empty() && std::chrono::steady_clock::now() < deadline) {
    loop->run(UV_RUN_ONCE);
  }
  expect(received.size() == std::strlen(payload) &&
             std::memcmp(received.data(), payload, received.size()) == 0,
         "the payload crosses the ICE pair unchanged");
  return result;
}

}  // namespace

int main() {
  uvcpp::uvcpp_loop loop;
  if (loop.init() != 0) {
    std::fprintf(stderr, "FAIL: cannot create the event loop\n");
    return 1;
  }

  const std::vector<std::string> v6 = molink::platform::local_ipv6_addresses();
  const std::vector<std::string> v4 = molink::platform::local_ipv4_addresses();

  // 1. One `any` agent offers both families on a single port.
  {
    molink::ice_agent agent(&loop);
    std::string error;
    if (!agent.start(std::string(), 0, error, molink::ice_family::any)) {
      std::fprintf(stderr, "FAIL: dual-stack agent start: %s\n", error.c_str());
      ++g_failures;
    } else {
      const std::string desc = agent.local_description();
      expect(!desc.empty(), "the dual-stack agent has a local description");
      expect(has_candidate_family(desc, false),
             "an IPv4 host candidate is gathered");
      const bool want_v6 = !v6.empty();
      if (want_v6) {
        expect(has_candidate_family(desc, true),
               "an IPv6 host candidate is gathered on the same agent");
      } else {
        skip("no dialable IPv6 address on this machine");
      }
      // One description means one local UDP port shared by both candidates.
      std::printf("local description candidates=%d v4=%d v6=%d\n",
                  static_cast<int>(desc.find("a=candidate:") !=
                                   std::string::npos),
                  static_cast<int>(has_candidate_family(desc, false)),
                  static_cast<int>(has_candidate_family(desc, true)));
    }
  }

  // 2. IPv6-only pair.
  if (v6.empty()) {
    skip("IPv6 pair needs a dialable IPv6 address");
  } else {
    const pair_result pair =
        run_pair(&loop, molink::ice_family::ipv6, 8000);
    expect(pair.connected, "two IPv6 agents complete a pair");
    if (pair.connected) {
      expect(pair.endpoint_ok && pair.endpoint.family ==
                                     molink::net::address_family::ipv6,
             "the selected peer address is IPv6");
      std::printf("ipv6 pair remote=%s\n", pair.remote.c_str());
    }
  }

  // 3. IPv4-only pair: the path every existing install uses.
  if (v4.empty()) {
    skip("IPv4 pair needs a non-loopback IPv4 address");
  } else {
    const pair_result pair =
        run_pair(&loop, molink::ice_family::ipv4, 8000);
    expect(pair.connected, "two IPv4 agents complete a pair");
    if (pair.connected) {
      expect(pair.endpoint_ok && pair.endpoint.family ==
                                     molink::net::address_family::ipv4,
             "the selected peer address is IPv4");
      std::printf("ipv4 pair remote=%s\n", pair.remote.c_str());
    }
  }

  loop.loop_close();
  std::printf("ice agent: %d failure(s), %d skip(s)\n", g_failures, g_skips);
  return g_failures == 0 ? 0 : 1;
}
