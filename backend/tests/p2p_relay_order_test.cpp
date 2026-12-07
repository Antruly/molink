#include "p2p/p2p_manager.h"

#include <cstdio>
#include <string>
#include <vector>

namespace {

int failures = 0;

void check(bool ok, const char* what) {
  if (!ok) {
    std::fprintf(stderr, "FAIL: %s\n", what);
    ++failures;
  }
}

molink::server_client::relay_endpoint endpoint(const std::string& protocol,
                                               int port) {
  molink::server_client::relay_endpoint out;
  out.protocol = protocol;
  out.host = "203.0.113.7";
  out.port = port;
  return out;
}

std::string names(const std::vector<molink::server_client::relay_endpoint>& v) {
  std::string out;
  for (const auto& endpoint : v) {
    if (!out.empty()) out += ',';
    out += endpoint.protocol;
  }
  return out;
}

}  // namespace

int main() {
  // QUIC moves first; everything else keeps the directory's relative order.
  std::vector<molink::server_client::relay_endpoint> ordered{
      endpoint("tcp", 7001), endpoint("quic", 7002),
      endpoint("http3", 7003)};
  molink::order_relay_endpoints(ordered);
  check(names(ordered) == "quic,tcp,http3",
        "tcp,quic,http3 -> quic,tcp,http3");

  // Several QUIC endpoints keep their own relative order too.
  std::vector<molink::server_client::relay_endpoint> many{
      endpoint("tcp", 1), endpoint("quic", 2), endpoint("http3", 3),
      endpoint("tcp", 4), endpoint("quic", 5), endpoint("websocket", 6)};
  molink::order_relay_endpoints(many);
  check(names(many) == "quic,quic,tcp,http3,tcp,websocket",
        "multiple QUIC endpoints stay stable");
  check(many[0].port == 2 && many[1].port == 5,
        "QUIC endpoints keep their relative order");

  // No QUIC: nothing moves.
  std::vector<molink::server_client::relay_endpoint> tcp_only{
      endpoint("tcp", 1), endpoint("http3", 2)};
  molink::order_relay_endpoints(tcp_only);
  check(names(tcp_only) == "tcp,http3", "non-QUIC order is untouched");

  check(molink::prefers_quic("quic"), "quic is preferred");
  check(!molink::prefers_quic("tcp"), "tcp is not preferred");
  check(!molink::prefers_quic("http3"), "http3 is not preferred");

  // A QUIC listener that never came up (port 0) advertises nothing.
  check(molink::advertised_quic_endpoints(0, "203.0.113.7").empty(),
        "port 0 advertises nothing");
  check(molink::advertised_quic_endpoints(-1, "203.0.113.7").empty(),
        "negative port advertises nothing");

  const auto advertised =
      molink::advertised_quic_endpoints(4433, "203.0.113.7");
  check(advertised.size() == 1, "a live port advertises one endpoint");
  if (advertised.size() == 1) {
    check(advertised[0].protocol == "quic", "advertised protocol is quic");
    check(advertised[0].port == 4433, "advertised port matches");
    check(advertised[0].host == "203.0.113.7", "advertised host matches");
  }

  // An IPv6 `Host` header reaches the advertiser bracketed, but the `host`
  // field is what a peer resolves: brackets there fail getaddrinfo.
  const auto v6 = molink::advertised_quic_endpoints(4433, "[::1]");
  check(v6.size() == 1, "a bracketed IPv6 host still advertises");
  if (v6.size() == 1) {
    check(v6[0].host == "::1", "brackets are stripped from the advertised host");
  }

  // A wildcard bind address is not a door a peer can dial.
  check(molink::advertised_quic_endpoints(4433, "0.0.0.0").empty(),
        "0.0.0.0 advertises nothing");
  check(molink::advertised_quic_endpoints(4433, "::").empty(),
        ":: advertises nothing");
  check(molink::advertised_quic_endpoints(4433, "").empty(),
        "an empty host advertises nothing");

  if (failures == 0) {
    std::printf("p2p relay order: all checks passed\n");
    return 0;
  }
  std::fprintf(stderr, "p2p relay order: %d check(s) failed\n", failures);
  return 1;
}
