#pragma once

// The blocking HTTP client used by the self-updater.
//
// It lives in its own translation unit (rather than inside update_service.cpp)
// so the network test can exercise the exact routine the updater uses without
// pulling in the installer, the state machine or a platform shell.
//
// Two properties are deliberate:
//
//  * Redirects are followed by hand. libuvcpp's automatic following is
//    same-origin only (an SSRF guard), while GitHub release assets always
//    redirect from github.com to release-assets.githubusercontent.com. Every
//    hop therefore gets a fresh client, which is also what gives the new
//    origin its own SNI, Host header and TLS context.
//  * A transport failure (DNS, TCP, TLS, a reset mid-response) is retried
//    twice with exponential backoff. The redirect chain is restarted from the
//    original URL, so DNS is resolved again: a poisoned or stale answer is the
//    most common reason for a one-off failure on the release path.

#include <cstdint>
#include <string>
#include <utility>
#include <vector>

namespace molink {
namespace update_http {

struct parsed_url {
  bool tls = true;
  std::string host;
  int port = 443;
  std::string target = "/";
  std::string host_header;
};

/// Split an http:// or https:// URL into the pieces a Host header and a
/// connect() call need. Returns false and fills `error` on anything else.
bool parse_url(const std::string& raw, parsed_url& out, std::string& error);

/// Resolve a Location header against the URL it came from.
std::string resolve_location(const std::string& base,
                             const std::string& location);

struct result {
  int status = 0;
  std::string body;
  std::string content_range;
  std::string location;
  std::string error;
  /// How many transport attempts this request consumed (1 = first try).
  int attempts = 0;
  /// "ok" or the peer-verification message from libuvcpp; empty when no TLS
  /// session was established at all.
  std::string peer_verify;
  /// True when the request went through TLS.
  bool tls = false;
  /// ALPN negotiated on the wire. libuvcpp's synchronous HTTPS API pins
  /// this to http/1.1 internally but does not expose the selected value, so
  /// it is empty here; the network test reports it separately.
  std::string alpn;
};

/// One GET, following redirects by hand.
///
/// @param max_redirects  How many 3xx responses to follow. 0 returns the 3xx
///        to the caller (used by the network test to inspect GitHub's
///        Location), 5 is the updater's limit.
///
/// Transport failures are retried twice (500 ms, then 1 s). HTTP status codes
/// are never retried: a 4xx/5xx is a considered answer, not a flake.
bool get(const std::string& url,
         const std::vector<std::pair<std::string, std::string>>& headers,
         int timeout_ms, result& out, int max_redirects = 5);

}  // namespace update_http
}  // namespace molink
