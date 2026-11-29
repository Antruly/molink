#include "update_http.h"

#include <chrono>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <string>
#include <thread>
#include <type_traits>
#include <utility>

#include <uv.h>

#include <web/uvcpp_http_client.h>
#include <web/uvcpp_http_common.h>
#include <web/uvcpp_http_request.h>
#include <web/uvcpp_http_response.h>

#include "version.h"

#if UVCPP_OPENSSL_ENABLE
#include <ssl/uvcpp_ssl.h>
#include <ssl/uvcpp_ssl_context.h>
#endif

namespace molink {
namespace update_http {
namespace {

namespace fs = std::filesystem;

constexpr int kMaxAttempts = 3;       // the first try plus two retries
constexpr int kRetryBaseDelayMs = 500;  // 500 ms, then 1 s
constexpr int kConnectTimeoutMs = 15000;

std::string env_value(const char* name) {
  const char* value = std::getenv(name);
  return value == nullptr ? std::string() : std::string(value);
}

/// The system trust bundle, in the places OpenSSL-based builds usually find
/// it. libuvcpp's CLIENT context is supposed to load the system store, but the
/// release archive built against a minimal OpenSSL did not, which turned every
/// GitHub request into "unable to get local issuer certificate".
std::string ca_bundle_path() {
  for (const char* name : {"SSL_CERT_FILE", "CURL_CA_BUNDLE"}) {
    const std::string value = env_value(name);
    if (!value.empty()) {
      std::error_code ec;
      if (fs::is_regular_file(value, ec)) return value;
    }
  }
#if defined(_WIN32)
  // No portable PEM path is guaranteed on Windows; the OpenSSL build linked
  // into the release kit reads the Windows certificate store itself.
  return std::string();
#else
  for (const char* path : {
           "/etc/ssl/certs/ca-certificates.crt",
           "/etc/pki/tls/certs/ca-bundle.crt",
           "/etc/ssl/ca-bundle.pem",
           "/etc/pki/tls/cacert.pem",
           "/etc/ssl/cert.pem",
       }) {
    std::error_code ec;
    if (fs::is_regular_file(path, ec)) return path;
  }
  return std::string();
#endif
}

/// The 32-bit Windows 7 build links a libuvcpp that predates
/// `set_follow_redirects` and `peer_verify_error`. Detect the members instead
/// of requiring them: a plain `...` fallback cannot be used here because
/// passing a non-copyable client through varargs needs its deleted copy
/// constructor.
template <typename T, typename = void>
struct has_follow_redirects : std::false_type {};
template <typename T>
struct has_follow_redirects<
    T, std::void_t<decltype(std::declval<T&>().set_follow_redirects(false))>>
    : std::true_type {};

template <typename T, typename = void>
struct has_peer_verify_error : std::false_type {};
template <typename T>
struct has_peer_verify_error<
    T, std::void_t<decltype(std::declval<T&>().peer_verify_error())>>
    : std::true_type {};

/// The `if constexpr` must live inside a template: in a plain function the
/// discarded branch is still name-looked-up, and the Windows 7 toolchain
/// rejects the call before the trait can switch it off.
template <typename Client>
void set_no_follow_redirects(Client& client) {
  if constexpr (has_follow_redirects<Client>::value) {
    client.set_follow_redirects(false);
  }
}

template <typename Client>
std::string peer_verify_or_empty(Client& client) {
  if constexpr (has_peer_verify_error<Client>::value) {
    return client.peer_verify_error();
  }
  return std::string();
}

std::string with_peer_verify(std::string message, const std::string& verify) {
  if (!verify.empty() && verify != "ok") {
    message += " [peer verify: " + verify + "]";
  }
  return message;
}

/// Human-readable text for a libuv status code.
///
/// uv_strerror() cannot be used here: the Windows release kit ships a
/// libuvcpp archive that statically links libuv without exporting it, so the
/// symbol is an unresolved external at link time (LNK2019 on windows-core).
/// The transport failures that matter on this path are a small fixed set;
/// everything else falls back to strerror() on Unix and to the numeric code.
std::string transport_reason(int code) {
  switch (code) {
    case UV_EPROTO: return "protocol error";
    case UV_ETIMEDOUT: return "connection timed out";
    case UV_ECONNREFUSED: return "connection refused";
    case UV_ECONNRESET: return "connection reset by peer";
    case UV_ECONNABORTED: return "connection aborted";
    case UV_EPIPE: return "broken pipe";
    case UV_ENOTCONN: return "socket is not connected";
    case UV_EHOSTUNREACH: return "host unreachable";
    case UV_ENETUNREACH: return "network unreachable";
    case UV_ENOENT: return "host not found";
    case UV_EACCES: return "permission denied";
    case UV_EOF: return "connection closed";
    case UV_ECANCELED: return "operation canceled";
    default: break;
  }
#if !defined(_WIN32)
  const char* text = std::strerror(code < 0 ? -code : code);
  if (text != nullptr && *text != '\0') return text;
#endif
  return "error code " + std::to_string(code);
}

/// A transport-level failure worth retrying: DNS, TCP or TLS setup, or a
/// connection that died between the request and the response. A malformed
/// URL, an unsupported scheme and a redirect loop are not retried.
enum class failure_kind { none, url, tls_unsupported, connect, request,
                          redirects };

/// One request, following redirects by hand. `retryable` tells get() whether
/// another attempt could plausibly succeed.
bool get_once(const std::string& url,
              const std::vector<std::pair<std::string, std::string>>& headers,
              int timeout_ms, int max_redirects, result& out,
              failure_kind& kind) {
  kind = failure_kind::none;
#if UVCPP_OPENSSL_ENABLE
  uvcpp::uvcpp_ssl_context tls_context(uvcpp::tls_mode::CLIENT);
  tls_context.set_verify_mode(uvcpp::tls_verify_mode::PEER_STRICT);
  const std::string ca_path = ca_bundle_path();
  if (!ca_path.empty()) tls_context.load_ca_file(ca_path);
#endif

  std::string current = url;
  for (int hop = 0; hop <= max_redirects; ++hop) {
    parsed_url parsed;
    std::string parse_error;
    if (!parse_url(current, parsed, parse_error)) {
      out.error = "invalid update URL: " + parse_error;
      kind = failure_kind::url;
      return false;
    }
    if (parsed.tls) {
      out.tls = true;
#if !UVCPP_OPENSSL_ENABLE
      out.error = "this build has no TLS support";
      kind = failure_kind::tls_unsupported;
      return false;
#endif
    }

    uvcpp::uvcpp_http_client client;
#if UVCPP_OPENSSL_ENABLE
    if (parsed.tls) client.set_ssl_context(&tls_context);
#endif
    // Cross-origin redirects are handled below; leaving this off avoids two
    // layers silently disagreeing about which origin may be followed. The
    // Windows 7 (MinGW) build links an older libuvcpp that predates this
    // setter, so call it only when the member exists.
    set_no_follow_redirects(client);
    const int connected = client.connect_wait(parsed.host.c_str(), parsed.port,
                                              kConnectTimeoutMs);
    const std::string verify = peer_verify_or_empty(client);
    if (connected != 0) {
      out.peer_verify = verify;
      const std::string reason = transport_reason(connected);
      out.error = with_peer_verify(
          "connect to " + parsed.host + " failed: " + reason + " (code " +
              std::to_string(connected) + ")",
          verify);
      kind = failure_kind::connect;
      return false;
    }

    uvcpp::uvcpp_http_request request =
        uvcpp::uvcpp_http_request::make_get(parsed.target.c_str());
    request.set_header("Host", parsed.host_header);
    request.set_header("User-Agent", "molink/" MOLINK_VERSION);
    request.set_header("Accept", "application/vnd.github+json");
    request.set_header("Connection", "close");
    for (const auto& header : headers) {
      request.set_header(header.first, header.second);
    }

    uvcpp::uvcpp_http_response response;
    int rc = 0;
#if UVCPP_OPENSSL_ENABLE
    if (parsed.tls) {
      rc = client.send_wait_ssl(request, response, timeout_ms);
    } else {
      rc = client.send_wait(request, response, timeout_ms);
    }
#else
    rc = client.send_wait(request, response, timeout_ms);
#endif
    out.peer_verify = peer_verify_or_empty(client);
    if (rc != 0) {
      const std::string reason = transport_reason(rc);
      out.error = with_peer_verify(
          "request to " + parsed.host + " failed: " + reason + " (code " +
              std::to_string(rc) + ")",
          out.peer_verify);
      kind = failure_kind::request;
      return false;
    }
    const int status = static_cast<int>(response.status_code);
    if (status == 301 || status == 302 || status == 303 || status == 307 ||
        status == 308) {
      const std::string location =
          uvcpp::http_get_header(response.headers, "location", std::string());
      if (!location.empty()) {
        if (max_redirects == 0) {
          // The caller asked for the redirect itself (the network test
          // inspects GitHub's Location before requesting it).
          out.status = status;
          out.location = location;
          out.content_range = uvcpp::http_get_header(
              response.headers, "content-range", std::string());
          out.body = response.body.to_string();
          return true;
        }
        if (hop == max_redirects) {
          out.error = "too many redirects (more than " +
                      std::to_string(max_redirects) + ")";
          kind = failure_kind::redirects;
          return false;
        }
        current = resolve_location(current, location);
        continue;
      }
    }
    out.status = status;
    out.content_range = uvcpp::http_get_header(
        response.headers, "content-range", std::string());
    out.location =
        uvcpp::http_get_header(response.headers, "location", std::string());
    out.body = response.body.to_string();
    return true;
  }
  out.error = "too many redirects (more than " + std::to_string(max_redirects) +
              ")";
  kind = failure_kind::redirects;
  return false;
}

}  // namespace

bool parse_url(const std::string& raw, parsed_url& out, std::string& error) {
  std::string rest;
  if (raw.rfind("https://", 0) == 0) {
    out.tls = true;
    out.port = 443;
    rest = raw.substr(8);
  } else if (raw.rfind("http://", 0) == 0) {
    out.tls = false;
    out.port = 80;
    rest = raw.substr(7);
  } else {
    error = "only http:// and https:// URLs are supported";
    return false;
  }
  const std::size_t slash = rest.find('/');
  const std::string authority =
      slash == std::string::npos ? rest : rest.substr(0, slash);
  out.target = slash == std::string::npos ? "/" : rest.substr(slash);
  std::string port_text;
  if (!authority.empty() && authority.front() == '[') {
    const std::size_t close = authority.find(']');
    if (close == std::string::npos) {
      error = "invalid IPv6 host";
      return false;
    }
    out.host = authority.substr(1, close - 1);
    if (close + 1 < authority.size() && authority[close + 1] == ':') {
      port_text = authority.substr(close + 2);
    }
  } else {
    const std::size_t colon = authority.rfind(':');
    if (colon != std::string::npos && authority.find(':') == colon) {
      out.host = authority.substr(0, colon);
      port_text = authority.substr(colon + 1);
    } else {
      out.host = authority;
    }
  }
  if (out.host.empty()) {
    error = "URL has no host";
    return false;
  }
  if (!port_text.empty()) {
    try {
      out.port = std::stoi(port_text);
    } catch (...) {
      error = "URL has an invalid port";
      return false;
    }
    if (out.port <= 0 || out.port > 65535) {
      error = "URL has an invalid port";
      return false;
    }
  }
  const bool default_port = (out.tls && out.port == 443) ||
                            (!out.tls && out.port == 80);
  out.host_header = out.host.find(':') != std::string::npos
                        ? "[" + out.host + "]"
                        : out.host;
  if (!default_port) out.host_header += ":" + std::to_string(out.port);
  return true;
}

std::string resolve_location(const std::string& base,
                             const std::string& location) {
  if (location.rfind("http://", 0) == 0 ||
      location.rfind("https://", 0) == 0) {
    return location;
  }
  const std::size_t scheme_end = base.find("://");
  if (scheme_end == std::string::npos) return location;
  const std::string scheme = base.substr(0, scheme_end);
  if (location.rfind("//", 0) == 0) return scheme + ":" + location;
  const std::string rest = base.substr(scheme_end + 3);
  const std::size_t slash = rest.find('/');
  const std::string authority =
      slash == std::string::npos ? rest : rest.substr(0, slash);
  if (!location.empty() && location.front() == '/') {
    return scheme + "://" + authority + location;
  }
  const std::string dir =
      slash == std::string::npos ? "/" : rest.substr(0, slash + 1);
  return scheme + "://" + authority + dir + location;
}

bool get(const std::string& url,
         const std::vector<std::pair<std::string, std::string>>& headers,
         int timeout_ms, result& out, int max_redirects) {
  out = result{};
  for (int attempt = 0; attempt < kMaxAttempts; ++attempt) {
    result attempt_result;
    failure_kind kind = failure_kind::none;
    const bool ok = get_once(url, headers, timeout_ms, max_redirects,
                             attempt_result, kind);
    attempt_result.attempts = attempt + 1;
    if (ok) {
      out = std::move(attempt_result);
      return true;
    }
    const bool retryable = kind == failure_kind::connect ||
                           kind == failure_kind::request;
    out = std::move(attempt_result);
    if (!retryable || attempt + 1 == kMaxAttempts) {
      if (retryable) {
        out.error += " after " + std::to_string(kMaxAttempts) + " attempts";
      }
      return false;
    }
    // Exponential backoff, restarting from the original URL so the host name
    // is resolved again: a stale or poisoned DNS answer is the usual reason
    // for a one-off connect failure on the release path.
    std::this_thread::sleep_for(std::chrono::milliseconds(
        kRetryBaseDelayMs << attempt));
  }
  return false;
}

}  // namespace update_http
}  // namespace molink
