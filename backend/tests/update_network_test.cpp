// Live network test for the updater's HTTPS path (issue #198).
//
// The updater used to fail with "request failed (code -71)" while `curl` to the
// same asset succeeded. -71 is UV_EPROTO: on the synchronous libuvcpp path the
// TLS handshake already succeeded (the error was reported by send_wait_ssl, not
// connect_wait), so the interesting questions were ALPN, SNI on the second hop
// and the Range request. This test answers them against the real hosts:
//
//   A) the release API (no redirect)
//   B) the asset URL (302 to the CDN)
//   C) the CDN target from B's Location
//
// It is skipped by default because it needs the public internet:
//
//   MOLINK_NET_TESTS=1 ctest -R update_network --output-on-failure
//
// A raw OpenSSL probe prints the negotiated ALPN and, on failure, the string
// from ERR_error_string_n(); libuvcpp's synchronous HTTP client does not expose
// its SSL* (and clears the error queue before returning), so that part cannot
// come from the production path.
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <cerrno>
#include <string>
#include <vector>

#include "update_http.h"

#if defined(MOLINK_NET_TEST_OPENSSL) && !defined(_WIN32)
#include <openssl/err.h>
#include <openssl/ssl.h>

#include <arpa/inet.h>
#include <fcntl.h>
#include <netdb.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>
#endif

namespace {

constexpr const char* kApiUrl =
    "https://api.github.com/repos/Antruly/molink/releases/latest";
constexpr const char* kAssetUrl =
    "https://github.com/Antruly/molink/releases/download/"
    "v0.12.42/moLink-0.12.42-x86_64.AppImage";

int failures = 0;

void report(bool ok, const std::string& what) {
  if (ok) {
    std::printf("  PASS: %s\n", what.c_str());
  } else {
    ++failures;
    std::printf("  FAIL: %s\n", what.c_str());
  }
}

std::string first_bytes(const std::string& body, std::size_t count) {
  const std::size_t take = body.size() < count ? body.size() : count;
  std::string out;
  out.reserve(take);
  for (std::size_t i = 0; i < take; ++i) {
    const unsigned char c = static_cast<unsigned char>(body[i]);
    if (c >= 0x20 && c < 0x7f) {
      out.push_back(static_cast<char>(c));
    } else {
      char escaped[5] = {};
      std::snprintf(escaped, sizeof(escaped), "\\x%02x", c);
      out += escaped;
    }
  }
  return out;
}

void print_result(const char* label, const molink::update_http::result& r) {
  std::printf("%s\n", label);
  std::printf("  attempts=%d status=%d tls=%s peer_verify=[%s]\n", r.attempts,
              r.status, r.tls ? "yes" : "no", r.peer_verify.c_str());
  if (!r.content_range.empty()) {
    std::printf("  content-range=%s\n", r.content_range.c_str());
  }
  if (!r.location.empty()) {
    std::printf("  location=%s\n", r.location.c_str());
  }
  if (!r.error.empty()) {
    std::printf("  error=%s\n", r.error.c_str());
  }
  std::printf("  body_bytes=%zu first64=[%s]\n", r.body.size(),
              first_bytes(r.body, 64).c_str());
}

#if defined(MOLINK_NET_TEST_OPENSSL) && !defined(_WIN32)
/// One raw TLS handshake, only to report what the wire negotiated. The
/// production path is update_http::get(); this probe is informational and its
/// failures do not fail the test — the same host may be unreachable for both.
bool raw_tls_probe(const std::string& host, int port,
                   const std::vector<std::string>& protos) {
  addrinfo hints{};
  hints.ai_family = AF_UNSPEC;
  hints.ai_socktype = SOCK_STREAM;
  addrinfo* addresses = nullptr;
  const std::string port_text = std::to_string(port);
  if (::getaddrinfo(host.c_str(), port_text.c_str(), &hints, &addresses) != 0 ||
      addresses == nullptr) {
    std::printf("  raw-tls %s: DNS lookup failed\n", host.c_str());
    return false;
  }

  int fd = -1;
  for (addrinfo* ai = addresses; ai != nullptr; ai = ai->ai_next) {
    fd = ::socket(ai->ai_family, ai->ai_socktype, ai->ai_protocol);
    if (fd < 0) continue;
    const int flags = ::fcntl(fd, F_GETFL, 0);
    ::fcntl(fd, F_SETFL, flags | O_NONBLOCK);
    if (::connect(fd, ai->ai_addr, ai->ai_addrlen) == 0 ||
        errno == EINPROGRESS) {
      pollfd pfd{fd, POLLOUT, 0};
      if (::poll(&pfd, 1, 10000) == 1) {
        int so_error = 0;
        socklen_t len = sizeof(so_error);
        ::getsockopt(fd, SOL_SOCKET, SO_ERROR, &so_error, &len);
        if (so_error == 0) break;
      }
    }
    ::close(fd);
    fd = -1;
  }
  ::freeaddrinfo(addresses);
  if (fd < 0) {
    std::printf("  raw-tls %s: TCP connect failed\n", host.c_str());
    return false;
  }
  ::fcntl(fd, F_SETFL, ::fcntl(fd, F_GETFL, 0) & ~O_NONBLOCK);

  bool ok = false;
  SSL_CTX* ctx = SSL_CTX_new(TLS_client_method());
  if (ctx == nullptr) {
    ::close(fd);
    return false;
  }
  SSL_CTX_set_default_verify_paths(ctx);
  SSL_CTX_set_verify(ctx, SSL_VERIFY_PEER, nullptr);
  SSL* ssl = SSL_new(ctx);
  if (ssl != nullptr) {
    SSL_set_fd(ssl, fd);
    SSL_set_tlsext_host_name(ssl, host.c_str());
    SSL_set1_host(ssl, host.c_str());
    unsigned char wire[256] = {};
    std::size_t used = 0;
    for (const std::string& proto : protos) {
      const std::size_t need = proto.size() + 1;
      if (used + need > sizeof(wire)) break;
      wire[used++] = static_cast<unsigned char>(proto.size());
      std::memcpy(wire + used, proto.data(), proto.size());
      used += proto.size();
    }
    SSL_set_alpn_protos(ssl, wire, static_cast<unsigned int>(used));

    ERR_clear_error();
    const int rc = SSL_connect(ssl);
    if (rc == 1) {
      const unsigned char* selected = nullptr;
      unsigned int selected_len = 0;
      SSL_get0_alpn_selected(ssl, &selected, &selected_len);
      std::printf("  raw-tls %s: sni=%s alpn=%s version=%s\n", host.c_str(),
                  SSL_get_servername(ssl, TLSEXT_NAMETYPE_host_name) != nullptr
                      ? SSL_get_servername(ssl, TLSEXT_NAMETYPE_host_name)
                      : "(none)",
                  selected_len == 0
                      ? "(none)"
                      : std::string(reinterpret_cast<const char*>(selected),
                                    selected_len)
                            .c_str(),
                  SSL_get_version(ssl));
      ok = true;
    } else {
      const int ssl_error = SSL_get_error(ssl, rc);
      char message[256] = {};
      const unsigned long queued = ERR_get_error();
      if (queued != 0) {
        ERR_error_string_n(queued, message, sizeof(message));
      }
      std::printf(
          "  raw-tls %s: handshake failed ssl_error=%d errno=%d(%s) err=[%s]\n",
          host.c_str(), ssl_error, errno, std::strerror(errno), message);
    }
    SSL_free(ssl);
  }
  SSL_CTX_free(ctx);
  ::close(fd);
  return ok;
}
#endif

void expect_http(const char* name, const std::string& url,
                 const std::vector<std::pair<std::string, std::string>>&
                     headers,
                 int max_redirects, bool want_redirect) {
  molink::update_http::result r;
  const bool ok =
      molink::update_http::get(url, headers, 30000, r, max_redirects);
  print_result(name, r);
  if (!ok) {
    report(false, std::string(name) + " returned a transport error");
    return;
  }
  if (want_redirect) {
    const bool is_redirect =
        r.status == 301 || r.status == 302 || r.status == 303 ||
        r.status == 307 || r.status == 308;
    report(is_redirect && !r.location.empty(),
           std::string(name) + " returned a redirect with a Location");
  } else {
    report(r.status == 200 || r.status == 206,
           std::string(name) + " returned 200/206");
    report(!r.body.empty(), std::string(name) + " returned a body");
  }
}

}  // namespace

int main() {
  const char* enabled = std::getenv("MOLINK_NET_TESTS");
  if (enabled == nullptr || std::string(enabled) != "1") {
    std::printf(
        "SKIP: live network test; set MOLINK_NET_TESTS=1 to run it\n");
    return 77;
  }

  std::printf("== A: release API\n");
  expect_http("A api.github.com", kApiUrl, {}, 5, false);
#if defined(MOLINK_NET_TEST_OPENSSL) && !defined(_WIN32)
  raw_tls_probe("api.github.com", 443, {"http/1.1"});
#endif

  std::printf("== B: asset URL (redirect, not followed)\n");
  molink::update_http::result redirect;
  const bool b_ok = molink::update_http::get(kAssetUrl, {}, 30000, redirect, 0);
  print_result("B github.com", redirect);
  report(b_ok && !redirect.location.empty(),
         "B returned the 302 Location");
  if (!b_ok || redirect.location.empty()) return 1;
  const std::string target =
      molink::update_http::resolve_location(kAssetUrl, redirect.location);
  molink::update_http::parsed_url parsed;
  std::string parse_error;
  if (!molink::update_http::parse_url(target, parsed, parse_error)) {
    std::printf("FAIL: cannot parse C target: %s\n", parse_error.c_str());
    return 1;
  }
#if defined(MOLINK_NET_TEST_OPENSSL) && !defined(_WIN32)
  raw_tls_probe("github.com", 443, {"http/1.1"});
  // github.com also speaks h2. Demonstrating that the server offers it does
  // not make it the cause of -71: the synchronous client pins http/1.1, which
  // is exactly what this second probe shows being selected.
  raw_tls_probe("github.com", 443, {"h2", "http/1.1"});
#endif

  std::printf("== C: asset host from the Location\n");
  expect_http("C release-assets", target,
              {{"Range", "bytes=0-1023"}}, 5, false);
#if defined(MOLINK_NET_TEST_OPENSSL) && !defined(_WIN32)
  raw_tls_probe(parsed.host, parsed.port, {"http/1.1"});
#endif

  if (failures != 0) {
    std::printf("%d check(s) failed\n", failures);
    return 1;
  }
  std::printf("all live checks passed\n");
  return 0;
}
