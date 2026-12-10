// Query paths for the native shell's local proxy socket.
//
// Kept in its own header, free of Win32 and of the socket code, so the Linux
// tests can assert the exact query the core reads — the relay fallback depends
// on `relay=only` reaching /ws/connect, and a typo there would only show up as
// "P2P failed again" on a real machine.
#pragma once

#include <string>

namespace molink::net {

/// `/ws/connect?target=<id>[&client=<token>][&relay=only]` — the core resolves
/// the device id and picks the P2P/relay ladder. `relay_only` is the web page's
/// `forceRelay`: the same session, established through the fixed relay without
/// another ICE attempt.
inline std::string session_connect_path(const std::string& target,
                                        const std::string& client_token,
                                        bool relay_only) {
  std::string path = "/ws/connect?target=" + target;
  if (!client_token.empty()) path += "&client=" + client_token;
  if (relay_only) path += "&relay=only";
  return path;
}

/// `/ws/direct?host=<host>&port=<port>[&client=<token>]` — the core dials the
/// host itself. There is no relay on this path, so no relay flag.
inline std::string session_direct_proxy_path(const std::string& host, int port,
                                             const std::string& client_token) {
  std::string path = "/ws/direct?host=" + host +
                     "&port=" + std::to_string(port);
  if (!client_token.empty()) path += "&client=" + client_token;
  return path;
}

}  // namespace molink::net
