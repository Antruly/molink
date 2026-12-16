#include "net/directory_http.h"

#include <algorithm>
#include <atomic>
#include <cctype>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <iomanip>
#include <memory>
#include <mutex>
#include <regex>
#include <sstream>
#include <type_traits>
#include <utility>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "platform/socket.h"
#include "platform/time_convert.h"
#include "net/directory_stage.h"
#include "net/transport_reason.h"

#include <nlohmann/json.hpp>

#include <net/uvcpp_tcp_client.h>
#include <web/uvcpp_http_client.h>
#include <web/uvcpp_http_request.h>
#include <web/uvcpp_http_response.h>

#if UVCPP_OPENSSL_ENABLE
#include <ssl/uvcpp_ssl_context.h>
#endif

// getaddrinfo / getnameinfo / freeaddrinfo come from platform/socket.h: the
// resolver declarations differ per platform (netdb.h vs ws2tcpip.h) and this
// file must not know which one it got.

namespace molink {
namespace {

using steady_clock = std::chrono::steady_clock;

/// How long a keep-alive connection may sit idle before the next request
/// reconnects instead of reusing it.
///
/// Most directories and hops drop an idle connection somewhere in the 5-60 s
/// range without the FIN reaching this process (NAT expiry, load balancers,
/// the server's own idle sweep). Reusing that handle costs a full connect
/// anyway and, while libuvcpp still believes the socket is connected, the
/// first write is accepted locally and the failure surfaces as a bare
/// ECONNRESET. A dedicated connection is cheap here: the directory sees at
/// most one request every few seconds per core, and a fresh TLS session costs
/// one round trip. Reuse within the limit is kept for bursts (a session
/// starting several calls in a row).
// The directory closes an idle connection at 60 s (uvcpp_web_app slowloris
// sweep) and the heartbeat sends every 30 s, so an idle age of 4 s retired a
// perfectly good connection on every heartbeat: `keepalive stale after
// 30010ms, reconnecting` and a fresh TLS handshake every 30 s, which the
// directory saw as a handshake storm. Reuse until just below the server's
// idle sweep instead; a genuinely dead socket still fails its first write and
// is retried once on a fresh connection.
constexpr std::chrono::seconds kIdleConnectionReuseLimit{50};

struct parsed_url {
  std::string host;
  int port = 80;
  std::string base;
  bool tls = false;
};

bool parse_url(const std::string& raw, parsed_url& out, std::string& err) {
  std::string rest;
  if (raw.rfind("http://", 0) == 0) {
    out.port = 80;
    rest = raw.substr(7);
  } else if (raw.rfind("https://", 0) == 0) {
    out.port = 443;
    out.tls = true;
    rest = raw.substr(8);
  } else {
    err = "server URL must start with http:// or https://";
    return false;
  }
  while (!rest.empty() && rest.back() == '/') rest.pop_back();
  if (rest.empty()) {
    err = "server URL has no host";
    return false;
  }
  const std::size_t slash = rest.find('/');
  const std::string authority =
      slash == std::string::npos ? rest : rest.substr(0, slash);
  out.base = slash == std::string::npos ? std::string() : rest.substr(slash);
  std::string port_text;
  if (!authority.empty() && authority.front() == '[') {
    const std::size_t close = authority.find(']');
    if (close == std::string::npos) {
      err = "server URL has an invalid IPv6 host";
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
    err = "server URL has no host";
    return false;
  }
  if (!port_text.empty()) {
    try {
      out.port = std::stoi(port_text);
    } catch (...) {
      err = "server URL has an invalid port";
      return false;
    }
    if (out.port <= 0 || out.port > 65535) {
      err = "server URL has an invalid port";
      return false;
    }
  }
  return true;
}

/// Per-thread HTTP client cache. Every `uvcpp_http_client` owns its own uv
/// loop, and the heartbeat used to build and tear one down (loop included) for
/// every request. The client and its TLS context are kept until the thread
/// exits and rebuilt only when the endpoint changes or a request failed.
///
/// The context is declared before the client because the client keeps a raw
/// pointer to it: members are destroyed in reverse order, so the client goes
/// first (issue #56).
struct cached_http_client {
#if UVCPP_OPENSSL_ENABLE
  uvcpp::uvcpp_ssl_context tls_context{uvcpp::tls_mode::CLIENT};
#endif
  uvcpp::uvcpp_http_client client;
  std::string host;
  int port = 0;
  bool tls = false;
  /// The numeric address this client dialled, for the stage log.
  std::string address;
  /// When the last request on this connection finished. Used to retire an idle
  /// keep-alive connection before the peer's idle timeout turns it into a
  /// silent half-dead socket.
  steady_clock::time_point last_used{};
  /// Whether the cached TLS context was built with a skipped peer check.
  bool insecure_tls = false;
  /// Address-family policy the connection was dialled under. A runtime change
  /// (settings page or env pin) retires the cached connection so the next
  /// request dials under the new policy instead of silently reusing a family
  /// the user just turned off.
  bool ipv6_allowed = true;
  net::dial_family_preference family_preference =
      net::dial_family_preference::automatic;
#if UVCPP_OPENSSL_ENABLE
  std::string ca_path;
#endif
  bool configured = false;
};

// ---------------------------------------------------------------------------
// Bounded name resolution
// ---------------------------------------------------------------------------

/// Result handed from the resolver thread to the caller.
struct resolve_job {
  std::mutex mutex;
  std::condition_variable cv;
  bool done = false;
  std::vector<std::string> addresses;
};

/// At most one detached lookup may be in flight. A resolver that never answers
/// must not grow a thread per heartbeat retry; while the first lookup is stuck
/// every later request fails the same way without spawning another thread. The
/// flag clears once the stuck getaddrinfo returns, so a recovered resolver is
/// used again on the next attempt.
std::atomic<bool> g_resolve_in_flight{false};

bool numeric_address(const std::string& host, std::vector<std::string>& out) {
  addrinfo hints{};
  hints.ai_family = AF_UNSPEC;
  hints.ai_socktype = SOCK_STREAM;
  hints.ai_flags = AI_NUMERICHOST;
  addrinfo* result = nullptr;
  if (getaddrinfo(host.c_str(), nullptr, &hints, &result) != 0 ||
      result == nullptr) {
    if (result != nullptr) freeaddrinfo(result);
    return false;
  }
  for (addrinfo* it = result; it != nullptr; it = it->ai_next) {
    char text[NI_MAXHOST] = {};
    if (getnameinfo(it->ai_addr, it->ai_addrlen, text, sizeof(text), nullptr, 0,
                    NI_NUMERICHOST) == 0 &&
        text[0] != '\0') {
      out.emplace_back(text);
    }
  }
  freeaddrinfo(result);
  return !out.empty();
}

/// Resolve `host` to numeric addresses within `timeout_ms`.
///
/// Callers that already pass a literal address (the common case for a
/// retrying heartbeat after the first failure) never touch the resolver
/// thread. A timeout abandons the lookup: the helper thread owns its state
/// through a shared_ptr, so it may finish later without the caller.
bool resolve_host(const std::string& host, int port, int timeout_ms,
                  std::vector<std::string>& addresses, std::string& error) {
  addresses.clear();
  if (numeric_address(host, addresses)) return true;

  if (g_resolve_in_flight.exchange(true)) {
    error = "could not resolve the server host: a previous lookup is still "
            "in flight";
    return false;
  }

  auto job = std::make_shared<resolve_job>();
  char service[16] = {};
  std::snprintf(service, sizeof(service), "%d", port);
  try {
    std::thread([job, host, service] {
      addrinfo hints{};
      hints.ai_family = AF_UNSPEC;
      hints.ai_socktype = SOCK_STREAM;
      hints.ai_protocol = IPPROTO_TCP;
      addrinfo* result = nullptr;
      std::vector<std::string> found;
      const int rc = getaddrinfo(host.c_str(), service, &hints, &result);
      if (rc == 0 && result != nullptr) {
        for (addrinfo* it = result; it != nullptr; it = it->ai_next) {
          char text[NI_MAXHOST] = {};
          if (getnameinfo(it->ai_addr, it->ai_addrlen, text, sizeof(text),
                          nullptr, 0, NI_NUMERICHOST) != 0 ||
              text[0] == '\0') {
            continue;
          }
          if (std::find(found.begin(), found.end(), text) == found.end()) {
            found.emplace_back(text);
          }
        }
        freeaddrinfo(result);
      }
      // The resolver's own ranking is kept here; family preference belongs to
      // dial_order(), which knows whether IPv6 is currently trusted.
      {
        std::lock_guard<std::mutex> lock(job->mutex);
        job->addresses = std::move(found);
        job->done = true;
      }
      g_resolve_in_flight.store(false);
      job->cv.notify_all();
    }).detach();
  } catch (...) {
    g_resolve_in_flight.store(false);
    error = "could not resolve the server host";
    return false;
  }

  std::unique_lock<std::mutex> lock(job->mutex);
  if (!job->cv.wait_for(lock, std::chrono::milliseconds(timeout_ms),
                        [&job] { return job->done; })) {
    error = "could not resolve the server host (timed out)";
    return false;
  }
  addresses = job->addresses;
  lock.unlock();
  if (addresses.empty()) {
    error = "could not resolve the server host";
    return false;
  }
  return true;
}

// ---------------------------------------------------------------------------
// Driving libuvcpp's async client to a deadline
// ---------------------------------------------------------------------------

template <typename Done>
bool pump_until(uvcpp::uvcpp_http_client& client, Done done,
                steady_clock::time_point deadline) {
  while (!done()) {
    if (steady_clock::now() >= deadline) return false;
    client.run(UV_RUN_NOWAIT);
    std::this_thread::sleep_for(std::chrono::milliseconds(1));
  }
  return true;
}

struct connect_completion {
  std::atomic<bool> done{false};
  std::atomic<int> status{0};
};

/// One-line stage report for the directory transport.
///
/// The registration path used to be silent until a request failed, so the
/// first visible symptom of a bad directory was `server request failed (-104)`
/// from the p2p poll - with no way to tell DNS from TCP from TLS. These lines
/// name the stage, the address actually dialled and, for TLS, how long the
/// handshake took and what OpenSSL said. They go to stderr next to the other
/// `molink-server:` lines, and `MOLINK_TRANSPORT_LOG=0` silences them.
void tlog(const std::string& line) {
  static const bool enabled = [] {
    const char* value = std::getenv("MOLINK_TRANSPORT_LOG");
    return value == nullptr || *value == '\0' || std::strcmp(value, "0") != 0;
  }();
  if (!enabled) return;
  std::fprintf(stderr, "directory: %s\n", line.c_str());
  std::fflush(stderr);
}

/// Host name safe for a log line. With IPv6 turned off an IPv6-literal URL
/// (`http://[::1]:...`) must not put an IPv6 address in the log either.
std::string log_host(const std::string& host) {
  if (!net::dial_ipv6_allowed() && host.find(':') != std::string::npos) {
    return "ipv6-disabled";
  }
  return host;
}

std::string host_port_text(const std::string& host, int port) {
  return host + ":" + std::to_string(port);
}

std::string log_token(const std::string& raw, std::size_t max_length) {
  std::string out;
  bool last_underscore = false;
  for (char c : raw) {
    const bool alnum = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
                       (c >= '0' && c <= '9');
    if (alnum || c == '-' || c == '_' || c == '.' || c == ':') {
      out.push_back(c);
      last_underscore = false;
    } else if (!out.empty() && !last_underscore) {
      out.push_back('_');
      last_underscore = true;
    }
    if (out.size() >= max_length) break;
  }
  while (!out.empty() && out.back() == '_') out.pop_back();
  return out;
}

std::int64_t elapsed_ms(steady_clock::time_point from) {
  return std::chrono::duration_cast<std::chrono::milliseconds>(
             steady_clock::now() - from)
      .count();
}

/// The 32-bit Windows 7 build links a libuvcpp that predates the TLS accessors
/// used below (`get_tcp_client`, `peer_verify_error`, `get_last_error`,
/// `set_tls_server_name`, `set_tls_handshake_timeout_ms`). Each call is wrapped
/// in a trait so that build still compiles: it simply loses the SNI override
/// and the handshake-timer workaround.
template <typename T, typename = void>
struct has_get_tcp_client : std::false_type {};
template <typename T>
struct has_get_tcp_client<
    T, std::void_t<decltype(std::declval<T&>().get_tcp_client())>>
    : std::true_type {};

template <typename T, typename = void>
struct has_peer_verify_error : std::false_type {};
template <typename T>
struct has_peer_verify_error<
    T, std::void_t<decltype(std::declval<T&>().peer_verify_error())>>
    : std::true_type {};

template <typename T, typename = void>
struct has_get_last_error : std::false_type {};
template <typename T>
struct has_get_last_error<
    T, std::void_t<decltype(std::declval<T&>().get_last_error())>>
    : std::true_type {};

template <typename T, typename = void>
struct has_tls_server_name : std::false_type {};
template <typename T>
struct has_tls_server_name<
    T, std::void_t<decltype(std::declval<T&>().set_tls_server_name(
           std::declval<const std::string&>()))>> : std::true_type {};

template <typename T, typename = void>
struct has_handshake_timeout : std::false_type {};
template <typename T>
struct has_handshake_timeout<
    T, std::void_t<decltype(std::declval<T&>().set_tls_handshake_timeout_ms(0))>>
    : std::true_type {};

template <typename Tcp>
void set_sni_if_available(Tcp* tcp, const std::string& host) {
  if constexpr (has_tls_server_name<Tcp>::value) {
    tcp->set_tls_server_name(host);
  } else {
    (void)tcp;
    (void)host;
  }
}

/// libuvcpp's own handshake timer is armed with a uv timer handle that is only
/// closed inside ~uvcpp_tcp_client; the enclosing http client then calls
/// uv_loop_close() without pumping again, so a handshake abandoned on that path
/// leaves the timer in "closing" state and the whole loop leaks. This driver
/// owns the deadline and destroys the client between loop iterations, so
/// disabling the library timer is safe - when the build has the setter.
template <typename Tcp>
void disable_handshake_timer_if_available(Tcp* tcp) {
  if constexpr (has_handshake_timeout<Tcp>::value) {
    tcp->set_tls_handshake_timeout_ms(0);
  } else {
    (void)tcp;
  }
}

/// Point the TLS session at `host` even though the socket is already connected
/// to a literal address: SNI and PEER_STRICT both key off the name.
///
/// Returns true when the session really carries an SNI name, i.e. the build
/// exposes the setter and `host` is a name rather than an address literal.
///
/// The libuvcpp handshake timer is disabled for *every* TLS dial, name or
/// literal. Gating that on `host` looking like a name left the timer armed
/// for IP-literal dials, and the handle it leaks then makes `uv_loop_close()`
/// fail - one descriptor table per dial. Only the SNI override needs a name.
template <typename Client>
bool configure_tls_target_if_available(Client& client,
                                       const std::string& host) {
  if constexpr (has_get_tcp_client<Client>::value) {
    if (auto* tcp = client.get_tcp_client()) {
      const bool sni = net::is_sni_name(host) &&
                       has_tls_server_name<std::decay_t<decltype(*tcp)>>::value;
      if (sni) set_sni_if_available(tcp, host);
      disable_handshake_timer_if_available(tcp);
      return sni;
    }
  }
  (void)client;
  (void)host;
  return false;
}

template <typename Client>
std::string peer_verify_or_empty(Client& client) {
  if constexpr (has_peer_verify_error<Client>::value) {
    return client.peer_verify_error();
  }
  return std::string();
}

template <typename T>
int last_error_or_zero(T& client) {
  if constexpr (has_get_last_error<T>::value) {
    return client.get_last_error();
  }
  return 0;
}

// Negotiated TLS details, read back after the handshake so the stage line can
// say what actually came out of it. The accessor is optional: the Windows 7
// libuvcpp that lacks the handshake setters may also lack it.

template <typename Tcp, typename = void>
struct has_alpn_selected : std::false_type {};
template <typename Tcp>
struct has_alpn_selected<
    Tcp, std::void_t<decltype(std::declval<const Tcp&>().tls_alpn_selected())>>
    : std::true_type {};

template <typename Tcp, typename = void>
struct has_tls_last_ssl_error : std::false_type {};
template <typename Tcp>
struct has_tls_last_ssl_error<
    Tcp, std::void_t<decltype(std::declval<const Tcp&>().tls_last_ssl_error())>>
    : std::true_type {};

template <typename Tcp>
std::string tls_alpn_or_empty(const Tcp& tcp) {
  if constexpr (has_alpn_selected<Tcp>::value) {
    return tcp.tls_alpn_selected();
  }
  return std::string();
}

template <typename T>
auto tcp_client_if_available(T& client) -> decltype(client.get_tcp_client()) {
  if constexpr (has_get_tcp_client<T>::value) {
    return client.get_tcp_client();
  }
  return nullptr;
}

/// `SSL_ERROR_*` recorded by the last failed handshake; 0 when unknown.
template <typename Client>
int tls_ssl_error_if_available(Client& client) {
  if constexpr (has_get_tcp_client<Client>::value) {
    using Tcp = std::decay_t<decltype(*client.get_tcp_client())>;
    if (auto* tcp = client.get_tcp_client()) {
      if constexpr (has_tls_last_ssl_error<Tcp>::value) {
        return tcp->tls_last_ssl_error();
      }
    }
  }
  return 0;
}




/// Describe why the last connect failed, preferring the transport status over
/// the TLS state: a TCP failure means no handshake ran, and libuvcpp reports
/// "no TLS session" for that case too, which hides "nothing is listening".
///
/// The wording comes from net::describe_connect_failure(), so the directory
/// status endpoint tells connection-refused, network-unreachable, timeout,
/// certificate and handshake failures apart instead of collapsing them into
/// one message.
std::string connect_error(cached_http_client& candidate, bool tls,
                          int status) {
  std::string verify;
  int code = status;
#if UVCPP_OPENSSL_ENABLE
  if (tls) {
    verify = peer_verify_or_empty(candidate.client);
    if (code == 0) code = last_error_or_zero(candidate.client);
  }
#endif
  (void)candidate;
  return net::describe_connect_failure(code, verify, tls);
}

/// Why this dial failed, in the vocabulary the stage lines and the fallback
/// policy share. A TCP failure is classified from the status alone; a TLS
/// failure also weighs OpenSSL's `SSL_ERROR_*` and the verification text.
net::dial_failure dial_failure_of(cached_http_client& candidate, bool tls,
                                  int status) {
  if (!tls) return net::classify_tcp_failure(status);
  const int ssl_error = tls_ssl_error_if_available(candidate);
  return net::classify_tls_failure(status, ssl_error,
                                   peer_verify_or_empty(candidate.client));
}

/// Read back the negotiated ALPN name for the `tls_ok` line.
std::string tls_alpn_name(cached_http_client& candidate) {
  if constexpr (has_get_tcp_client<uvcpp::uvcpp_http_client>::value) {
    using Tcp = std::decay_t<decltype(*candidate.client.get_tcp_client())>;
    if (auto* tcp = tcp_client_if_available(candidate.client)) {
      if constexpr (has_alpn_selected<Tcp>::value) {
        return log_token(tls_alpn_or_empty(*tcp), 16);
      }
    }
  }
  return std::string();
}

/// Connect `candidate` to one already-resolved numeric address.
///
/// The connect is asynchronous on the client's own loop; the caller pumps that
/// loop until the callback fires or the deadline passes. Passing a literal
/// address keeps libuv's asynchronous getaddrinfo (which cannot be cancelled)
/// out of the loop, so destroying the client after a timeout can always close
/// it.
///
/// Every line names its stage: `stage=tcp ... tcp_begin` before the connect,
/// `stage=tcp ... tcp=ok <ms> sni=.. tls_begin` when the socket is up, then
/// `stage=tls ... tls_ok <ms>` or `stage=tls ... tls_error=<code> <ms>
/// kind=<...>`. A failure therefore never degrades to a bare libuv number.
int connect_address(cached_http_client& candidate, const parsed_url& parsed,
                    const std::string& address, steady_clock::time_point deadline,
                    std::string& error, const net::dial_policy& policy,
                    int attempt, int attempts, bool fallback_next) {
  bool sni_applied = false;
#if UVCPP_OPENSSL_ENABLE
  if (parsed.tls) {
    // The TLS session must see the directory's name even though the socket
    // goes to the pre-resolved address: SNI and PEER_STRICT both key off it.
    // An IP literal is not a legal SNI name (RFC 6066 §3); libuvcpp skips it
    // and checks the certificate against the literal, so the line does not
    // claim one - but the call still runs to disable the library timer.
    sni_applied =
        configure_tls_target_if_available(candidate.client, parsed.host);
  }
#endif
  // Disabling libuvcpp's own handshake timer above leaves the driver as the
  // only bound on the handshake. Bound the TLS phase separately from the TCP
  // connect so a silent peer cannot consume the whole request budget: the
  // timer starts when TCP comes up, which is before the ClientHello reaches
  // the server, so the client gives up before the server's 10 s guard fires.
  const auto request_deadline = deadline;
  const auto tls_deadline = [&]() -> steady_clock::time_point {
    if (!parsed.tls || policy.handshake_timeout_ms <= 0) {
      return request_deadline;
    }
    const auto bound = steady_clock::now() +
                       std::chrono::milliseconds(policy.handshake_timeout_ms);
    return bound < request_deadline ? bound : request_deadline;
  };

  net::dial_line line;
  line.host = parsed.host;
  line.address = address;
  line.sni = sni_applied ? parsed.host : std::string();
  line.attempt = attempt;
  line.attempts = attempts;
  line.fallback_next = fallback_next;

  const steady_clock::time_point began = steady_clock::now();
  tlog(net::tcp_begin_line(line));
  auto completion = std::make_shared<connect_completion>();
  const int rc = candidate.client.connect(
      address.c_str(), parsed.port, [completion](int status) {
        completion->status.store(status);
        completion->done.store(true);
      });
  if (rc != 0) {
    line.status = rc;
    line.ms = elapsed_ms(began);
    line.reason = net::transport_reason(rc);
    error = connect_error(candidate, parsed.tls, rc);
    tlog(net::tcp_error_line(line, net::classify_tcp_failure(rc)));
    return rc;
  }

  // libuvcpp completes the connect callback only after a TLS handshake, but it
  // flips TCP_CLIENT_CONNECTED on the TCP layer as soon as the socket is up.
  // Watching that flag while the loop is pumped splits the one opaque
  // "connect" into tcp_ok and tls_begin, so a report can say whether the time
  // went into the network or into the handshake.
  bool tcp_reported = false;
  steady_clock::time_point tls_began = began;
  const auto watch_tcp = [&] {
    if (tcp_reported || !parsed.tls) return;
    auto* tcp = tcp_client_if_available(candidate.client);
    if (tcp == nullptr || !tcp->has_status(uvcpp::TCP_CLIENT_CONNECTED)) return;
    tcp_reported = true;
    tls_began = steady_clock::now();
    line.ms = elapsed_ms(began);
    tlog(net::tcp_ok_line(line));
  };
  const auto connected = pump_until(
      candidate.client,
      [&completion, &watch_tcp] {
        watch_tcp();
        return completion->done.load();
      },
      parsed.tls ? tls_deadline() : request_deadline);
  if (!connected) {
    const std::int64_t total_ms = elapsed_ms(began);
    error = net::describe_connect_failure(UV_ETIMEDOUT, std::string(),
                                          parsed.tls);
    line.ms = total_ms;
    if (!tcp_reported) {
      // The socket never came up inside the request budget.
      line.status = UV_ETIMEDOUT;
      line.reason = net::transport_reason(UV_ETIMEDOUT);
      tlog(net::tcp_error_line(line, net::dial_failure::timeout));
      return UV_ETIMEDOUT;
    }
    // TCP was up and the TLS phase hit the client-side bound.
    line.status = UV_ETIMEDOUT;
    line.ssl_error = 0;
    line.reason = "TLS handshake exceeded " +
                  std::to_string(policy.handshake_timeout_ms) + "ms";
    line.ms = elapsed_ms(tls_began);
    tlog(net::tls_error_line(line, net::dial_failure::timeout));
    return UV_ETIMEDOUT;
  }
  const int status = completion->status.load();
  const std::int64_t total_ms = elapsed_ms(began);
  if (status != 0) {
    const net::dial_failure failure = dial_failure_of(candidate, parsed.tls,
                                                      status);
    line.status = status;
    line.ms = tcp_reported && parsed.tls ? elapsed_ms(tls_began) : total_ms;
    line.reason = net::transport_reason(status);
    line.verify = log_token(peer_verify_or_empty(candidate.client), 64);
    if (line.verify == "ok") {
      // `ok` is the accessor's default before verification actually failed;
      // on a failed handshake it means "not a certificate problem". Printing
      // `verify=ok` next to `tls_error` reads like a contradiction.
      line.verify.clear();
    }
    error = connect_error(candidate, parsed.tls, status);
    const std::string stage_line =
        parsed.tls && tcp_reported
            ? net::tls_error_line(line, failure)
            : net::tcp_error_line(line, failure);
    tlog(stage_line +
         (tcp_reported || !parsed.tls ? std::string() : " (no tcp)"));
    return status;
  }
  line.ms = tcp_reported && parsed.tls ? elapsed_ms(tls_began) : total_ms;
  if (parsed.tls) {
    line.alpn = tls_alpn_name(candidate);
    // Certificate failures leave `verify=ok` behind even though they failed
    // earlier, so a success line must not carry a verification verdict at
    // all.
    line.verify.clear();
    tlog(net::tls_ok_line(line) +
         (tcp_reported ? std::string() : " (handshake unobserved)"));
  } else {
    tlog("stage=tcp dns=" + address + " tcp=ok " + std::to_string(total_ms) +
         "ms" + net::dial_attempt_suffix(line));
  }
  return 0;
}

struct send_completion {
  std::atomic<bool> done{false};
  std::atomic<int> status{0};
  std::shared_ptr<uvcpp::uvcpp_http_response> response;
};

// ---------------------------------------------------------------------------
// Log-safe failure details
// ---------------------------------------------------------------------------

std::string trim_copy(std::string value) {
  while (!value.empty() &&
         (value.back() == ' ' || value.back() == '\t' || value.back() == '\r' ||
          value.back() == '\n')) {
    value.pop_back();
  }
  std::size_t start = 0;
  while (start < value.size() &&
         (value[start] == ' ' || value[start] == '\t')) {
    ++start;
  }
  return value.substr(start);
}

/// Keys whose value must never reach a log line: the request carries the
/// device token and the invite code, and a directory error may echo them back.
bool secret_key(const std::string& key) {
  std::string lower;
  lower.reserve(key.size());
  for (char c : key) {
    lower.push_back(
        static_cast<char>(std::tolower(static_cast<unsigned char>(c))));
  }
  static const char* const kSecretKeys[] = {
      "token",   "access_token", "refresh_token", "relay_token",
      "invite",  "secret",       "password",      "passwd",
      "authorization", "cookie", "device_id",     "id",
      "ca"};
  for (const char* secret : kSecretKeys) {
    if (lower == secret) return true;
  }
  return false;
}

/// Redact values of sensitive JSON keys: `"token":"abc"` -> `"token":"***"`.
std::string redact_json_pairs(const std::string& text) {
  static const std::regex pair(
      R"re("([A-Za-z0-9_.-]+)"\s*:\s*"([^"]*)")re");
  std::string out;
  std::size_t last = 0;
  for (std::sregex_iterator it(text.begin(), text.end(), pair), end;
       it != end; ++it) {
    const std::smatch& match = *it;
    out.append(text, last,
               static_cast<std::size_t>(match.position()) - last);
    if (secret_key(match[1].str())) {
      out += '"' + match[1].str() + "\":\"***\"";
    } else {
      out += match.str();
    }
    last = static_cast<std::size_t>(match.position() + match.length());
  }
  out.append(text, last, std::string::npos);
  return out;
}

/// Redact values of sensitive `key=value` pairs (query strings, form bodies).
std::string redact_query_pairs(const std::string& text) {
  static const std::regex pair(R"re(([A-Za-z0-9_.-]+)=([^&\s"']+))re");
  std::string out;
  std::size_t last = 0;
  for (std::sregex_iterator it(text.begin(), text.end(), pair), end;
       it != end; ++it) {
    const std::smatch& match = *it;
    out.append(text, last,
               static_cast<std::size_t>(match.position()) - last);
    if (secret_key(match[1].str())) {
      out += match[1].str() + "=***";
    } else {
      out += match.str();
    }
    last = static_cast<std::size_t>(match.position() + match.length());
  }
  out.append(text, last, std::string::npos);
  return out;
}

/// Flatten a response body into one short log-safe line: redact credentials,
/// collapse whitespace and cut at 120 bytes on a UTF-8 boundary.
std::string sanitize_body_snippet(const std::string& body) {
  const std::string redacted = redact_query_pairs(redact_json_pairs(body));
  std::string out;
  bool pending_space = false;
  for (char raw : redacted) {
    const unsigned char c = static_cast<unsigned char>(raw);
    if (c == ' ' || c == '\t' || c == '\r' || c == '\n' || c < 0x20 ||
        c == 0x7f) {
      if (!out.empty()) pending_space = true;
      continue;
    }
    if (pending_space) {
      out.push_back(' ');
      pending_space = false;
    }
    out.push_back(raw);
  }
  while (!out.empty() && out.back() == ' ') out.pop_back();

  constexpr std::size_t kMaxBytes = 120;
  if (out.size() > kMaxBytes) {
    // `out[kMaxBytes]` is the first excluded byte. If it is a UTF-8
    // continuation, the character it belongs to started before the cut, so
    // back up to that lead byte (which `resize` then drops whole).
    std::size_t length = kMaxBytes;
    while (length > 0 &&
           (static_cast<unsigned char>(out[length]) & 0xc0) == 0x80) {
      --length;
    }
    out.resize(length);
  }
  return out;
}

/// Restrict a server-provided code to a single log token. `device_limit`
/// survives unchanged; a message becomes `Bad_Request`.
std::string sanitize_code(const std::string& raw) {
  std::string out;
  bool last_underscore = false;
  for (char c : raw) {
    const bool alnum = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
                       (c >= '0' && c <= '9');
    if (alnum || c == '-' || c == '_' || c == '.' || c == ':') {
      out.push_back(c);
      last_underscore = false;
    } else if (!out.empty() && !last_underscore) {
      out.push_back('_');
      last_underscore = true;
    }
    if (out.size() >= 64) break;
  }
  while (!out.empty() && out.back() == '_') out.pop_back();
  return out;
}

std::string extract_body_code(const std::string& body) {
  if (body.empty()) return std::string();
  try {
    const nlohmann::json document = nlohmann::json::parse(body);
    if (document.is_object()) {
      for (const char* key : {"code", "error"}) {
        const auto field = document.find(key);
        if (field == document.end()) continue;
        std::string raw;
        if (field->is_string()) {
          raw = field->get<std::string>();
        } else if (field->is_number_integer()) {
          raw = std::to_string(field->get<long long>());
        }
        const std::string code = sanitize_code(raw);
        if (!code.empty()) return code;
      }
    }
  } catch (...) {
    // Not JSON: fall through to the sanitized snippet.
  }
  return sanitize_body_snippet(body);
}

/// `Retry-After` is either delta-seconds or an HTTP-date; both are accepted.
int parse_retry_after(const std::string& raw) {
  const std::string value = trim_copy(raw);
  if (value.empty()) return 0;
  constexpr int kMaxSeconds = 7 * 24 * 60 * 60;
  bool digits = true;
  for (char c : value) {
    if (!std::isdigit(static_cast<unsigned char>(c))) {
      digits = false;
      break;
    }
  }
  if (digits) {
    try {
      const long seconds = std::stol(value);
      if (seconds <= 0) return 0;
      return static_cast<int>(std::min<long>(seconds, kMaxSeconds));
    } catch (...) {
      return 0;
    }
  }
  std::tm parsed{};
  std::istringstream stream(value);
  stream >> std::get_time(&parsed, "%a, %d %b %Y %H:%M:%S GMT");
  if (stream.fail()) return 0;
  const std::time_t when = platform::utc_time(&parsed);
  if (when == static_cast<std::time_t>(-1)) return 0;
  const std::time_t now = std::time(nullptr);
  if (when <= now) return 0;
  const double seconds = std::difftime(when, now);
  return static_cast<int>(std::min<double>(seconds, kMaxSeconds));
}

}  // namespace

bool directory_http_verify_peer(const directory_http_request& request) {
  return !request.insecure_tls;
}

bool directory_http_execute(const directory_http_request& request,
                            directory_http_result& result,
                            std::string& error) {
  result = directory_http_result{};
  std::string body;
  int http_status = 0;
  parsed_url parsed;
  if (!parse_url(request.url, parsed, error)) return false;
  std::string target = parsed.base + request.path;
  if (!request.query.empty()) target += "?" + request.query;

#if !UVCPP_OPENSSL_ENABLE
  if (parsed.tls) {
    error = "this build has no TLS support; use an http:// server URL";
    return false;
  }
#endif

  const int timeout_ms = request.timeout_ms > 0 ? request.timeout_ms : 5000;

  // One client per thread, kept until the thread ends. libuvcpp's client is
  // not safe to drive from two threads at once; the per-thread cache also
  // keeps a successful keep-alive connection around for the next request.
  thread_local std::unique_ptr<cached_http_client> cached;

  const auto matches_endpoint = [&](const cached_http_client& candidate) {
    if (!candidate.configured || candidate.host != parsed.host ||
        candidate.port != parsed.port || candidate.tls != parsed.tls) {
      return false;
    }
#if UVCPP_OPENSSL_ENABLE
    // A settings change can swap the CA file, and flipping the insecure-TLS
    // switch must also force a fresh context: the verify mode is set when the
    // context is built, so a reused connection would keep the old policy.
    if (candidate.ca_path != request.ca_path ||
        candidate.insecure_tls != request.insecure_tls) {
      return false;
    }
#endif
    if (candidate.ipv6_allowed != net::dial_ipv6_allowed() ||
        candidate.family_preference != net::dial_preference()) {
      return false;
    }
    return true;
  };

  const auto configure = [&](cached_http_client& candidate) {
    candidate.host = parsed.host;
    candidate.port = parsed.port;
    candidate.tls = parsed.tls;
    candidate.ipv6_allowed = net::dial_ipv6_allowed();
    candidate.family_preference = net::dial_preference();
#if UVCPP_OPENSSL_ENABLE
    candidate.ca_path = request.ca_path;
    candidate.insecure_tls = request.insecure_tls;
    if (parsed.tls) {
      candidate.tls_context.set_verify_mode(
          directory_http_verify_peer(request)
              ? uvcpp::tls_verify_mode::PEER_STRICT
              : uvcpp::tls_verify_mode::NONE);
      if (!request.ca_path.empty() &&
          !candidate.tls_context.load_ca_file(request.ca_path)) {
        error = "could not load the server CA file";
        return false;
      }
      candidate.client.set_ssl_context(&candidate.tls_context);
    }
#endif
    candidate.configured = true;
    return true;
  };

  // A connected keep-alive connection can carry the next request. Anything
  // else needs a new client: libuvcpp's client owns exactly one TCP handle and
  // cannot reconnect it once it closed (UV_EALREADY), so a dead idle
  // connection forces a rebuild.
  // `cached` is a thread_local, so the lambda uses it directly: capturing a
  // variable with static storage duration is ill-formed ([expr.prim.lambda]),
  // and MSVC rejects it (C3495) while GCC only warns.
  const auto reused = [&matches_endpoint] {
    return cached && matches_endpoint(*cached) &&
           cached->client.has_status(uvcpp::HTTP_CLIENT_CONNECTED);
  };

  // "Connected" is not the same as "still usable". The directory, a load
  // balancer or a NAT drops an idle connection without a FIN reaching us, and
  // libuvcpp keeps `HTTP_CLIENT_CONNECTED` until a read fails. Reusing that
  // half-dead handle fails the next write instantly with ECONNRESET (-104) -
  // which is exactly how the p2p poll reported every stale connection. Idle
  // connections are therefore retired before they can be reused.
  if (reused() && cached->last_used.time_since_epoch().count() != 0 &&
      steady_clock::now() - cached->last_used >= kIdleConnectionReuseLimit) {
    tlog("ip=" + cached->address + " keepalive stale after " +
         std::to_string(elapsed_ms(cached->last_used)) +
         "ms, reconnecting");
    cached.reset();
  }

  // Exactly one request is sent per call. A request that fails on a *reused*
  // connection has not been delivered: a half-closed keep-alive socket fails
  // the write before any byte leaves, so retrying it once on a fresh
  // connection cannot deliver it twice. A failed request on a connection this
  // call dialled is reported as before, so non-idempotent POSTs (a domain
  // rotate, a signaling create) are never repeated.
  for (int attempt = 0; attempt < 2; ++attempt) {
    const bool fresh_connection = !reused();
    if (fresh_connection) {
      // Resolve first: no libuv handle exists yet, so a resolver timeout
      // leaves nothing behind for the loop to wait on.
      std::vector<std::string> addresses;
      const steady_clock::time_point resolve_began = steady_clock::now();
      if (!resolve_host(parsed.host, parsed.port, timeout_ms, addresses,
                        error)) {
        tlog("dns=" + log_host(parsed.host) + " dns_error in " +
             std::to_string(elapsed_ms(resolve_began)) + "ms (" + error + ")");
        cached.reset();
        return false;
      }
      // With IPv6 disabled, drop IPv6 literals from the resolution result
      // right away: they never reach the dial loop (and never appear in the
      // log). Remember whether that is why nothing is left, so an IPv6-only
      // target gets the explicit diagnosis below.
      bool had_ipv6 = false;
      if (!net::dial_ipv6_allowed()) {
        addresses.erase(
            std::remove_if(
                addresses.begin(), addresses.end(),
                [&had_ipv6](const std::string& a) {
                  if (a.find(':') == std::string::npos) return false;
                  had_ipv6 = true;
                  return true;
                }),
            addresses.end());
      }
      tlog("dns=" + log_host(parsed.host) + " -> " +
           std::to_string(addresses.size()) + " address(es) in " +
           std::to_string(elapsed_ms(resolve_began)) + "ms");

      cached.reset();
      // Dial every resolved address in resolution order, falling back to the
      // next one when this one fails. The old loop already did that, but the
      // lines now say which attempt failed and that a fallback follows, so an
      // IPv6-first resolver result that refuses is visibly followed by IPv4.
      const net::dial_policy policy = net::dial_policy_from_env();
      const steady_clock::time_point deadline =
          steady_clock::now() + std::chrono::milliseconds(timeout_ms);
      const bool ipv6_first = net::dial_tries_ipv6_first();
      const std::vector<std::string> ordered = net::dial_order(addresses, ipv6_first);
      if (ordered.empty()) {
        const bool all_ipv6 =
            !net::dial_ipv6_allowed() &&
            (had_ipv6 ||
             std::any_of(addresses.begin(), addresses.end(),
                         [](const std::string& a) {
                           return a.find(':') != std::string::npos;
                         }));
        error = all_ipv6 ? "no usable address family (IPv6 disabled)"
                         : "could not resolve the server host";
        tlog("dns=" + log_host(parsed.host) + " dns_error (" + error + ")");
        cached.reset();
        return false;
      }
      const bool both_families =
          std::any_of(ordered.begin(), ordered.end(),
                      [](const std::string& a) { return a.find(':') != std::string::npos; }) &&
          std::any_of(ordered.begin(), ordered.end(),
                      [](const std::string& a) { return a.find(':') == std::string::npos; });
      bool connected = false;
      net::dial_failure last_failure = net::dial_failure::none;
      for (std::size_t index = 0; index < ordered.size(); ++index) {
        const std::string& address = ordered[index];
        const bool last = index + 1 >= ordered.size();
        cached.reset(new cached_http_client());
        if (!configure(*cached)) {
          cached.reset();
          return false;
        }
        cached->address = address;
        // A dead AAAA record must not eat the caller's whole budget: the first
        // IPv6 attempt yields to the IPv4 address after the head start.
        steady_clock::time_point attempt_deadline = deadline;
        const bool address_is_v6 = address.find(':') != std::string::npos;
        if (index == 0 && address_is_v6 && both_families &&
            net::dial_ipv6_headstart_ms() > 0) {
          const auto head_start = steady_clock::now() +
              std::chrono::milliseconds(net::dial_ipv6_headstart_ms());
          if (head_start < attempt_deadline) {
            attempt_deadline = head_start;
            tlog("ipv6 head start " + std::to_string(net::dial_ipv6_headstart_ms()) +
                 "ms before falling back to ipv4");
          }
        }
        const int status =
            connect_address(*cached, parsed, address, attempt_deadline, error, policy,
                            static_cast<int>(index) + 1,
                            static_cast<int>(ordered.size()), !last);
        if (status == 0) {
          connected = true;
          net::note_dial_family(address_is_v6);
          break;
        }
        // Classify before resetting: the TLS state (OpenSSL error, verify
        // text) lives on the client that is about to be destroyed.
        const net::dial_failure failure = dial_failure_of(*cached, parsed.tls,
                                                          status);
        last_failure = failure;
        cached.reset();
        // Give up when the request budget is spent, and never exceed it to
        // pay a fallback pause: the deadline belongs to the caller.
        const auto remaining = std::chrono::duration_cast<std::chrono::milliseconds>(
            deadline - steady_clock::now());
        if (remaining.count() <= 0) break;
        if (last) continue;
        const int pause = net::dial_retry_delay_ms(
            failure, std::min<int>(policy.retry_backoff_ms,
                                   static_cast<int>(remaining.count())));
        if (pause > 0) {
          // A transient TLS failure gets one short pause before the next
          // address; a refusal or an unreachable address moves on at once.
          tlog("fallback paused " + std::to_string(pause) +
               "ms kind=" + net::dial_failure_name(failure) +
               " next_attempt=" + std::to_string(index + 2) + "/" +
               std::to_string(ordered.size()));
          std::this_thread::sleep_for(std::chrono::milliseconds(pause));
        }
      }
      // The case behind issue #13: a host that runs the directory itself often
      // cannot reach its public name (no hairpin NAT), while the very same
      // service is listening on loopback of this machine. After every resolved
      // address failed below TLS, spend one more attempt on the same port at
      // loopback. When the directory is elsewhere this is an immediate
      // refusal; the caller's original error is kept either way.
      if (!connected && policy.loopback_retry) {
        const std::string retry =
            net::loopback_retry_address(last_failure, ordered, parsed.host);
        const auto remaining =
            std::chrono::duration_cast<std::chrono::milliseconds>(
                deadline - steady_clock::now());
        if (!retry.empty() && remaining.count() > 0) {
          const std::string original_error = error;
          tlog("stage=loopback retry=" + retry + " port=" +
               std::to_string(parsed.port) + " kind=" +
               net::dial_failure_name(last_failure) +
               " (the directory may run on this machine)");
          cached.reset(new cached_http_client());
          if (configure(*cached)) {
            cached->address = retry;
            const int attempt = static_cast<int>(ordered.size());
            const int status =
                connect_address(*cached, parsed, retry, deadline, error, policy,
                                attempt, attempt, false);
            if (status == 0) {
              connected = true;
              error.clear();
            } else {
              cached.reset();
              // The loopback attempt is a guess; its failure must not replace
              // the diagnosis of the address the URL actually named.
              error = original_error;
            }
          } else {
            cached.reset();
            error = original_error;
          }
        }
      }
      if (!connected) {
        if (error.empty()) error = "could not connect to the server";
        return false;
      }
    }

    auto outgoing = request.post
                        ? uvcpp::uvcpp_http_request::make_post(
                              target.c_str(), request.payload.c_str(),
                              request.payload.size(), "application/json")
                        : uvcpp::uvcpp_http_request::make_get(target.c_str());
    // The connection was made to a resolved address, so libuvcpp would
    // otherwise stamp the Host header with that address. Keep the name the URL
    // carried.
    outgoing.set_header("host", parsed.host);

    auto completion = std::make_shared<send_completion>();
    completion->response = std::make_shared<uvcpp::uvcpp_http_response>();
    const int rc = cached->client.send(
        outgoing, [completion](const uvcpp::uvcpp_http_response& response,
                               int status) {
          *completion->response = response;
          completion->status.store(status);
          completion->done.store(true);
        });
    if (rc != 0) {
      cached.reset();
      error = "server request failed (" + std::to_string(rc) + ")";
      tlog("send_error=" + std::to_string(rc) + " (" +
           net::transport_reason(rc) + ")" +
           (fresh_connection ? std::string(" on a fresh connection")
                             : std::string(", retrying on a fresh one")));
      if (fresh_connection) return false;
      continue;
    }

    const steady_clock::time_point send_deadline =
        steady_clock::now() + std::chrono::milliseconds(timeout_ms);
    if (!pump_until(cached->client,
                    [&completion] { return completion->done.load(); },
                    send_deadline)) {
      cached.reset();
      error = "server request timed out";
      tlog("send_error=timeout after " + std::to_string(timeout_ms) + "ms");
      return false;
    }
    const int status = completion->status.load();
    if (status != 0) {
#if UVCPP_OPENSSL_ENABLE
      const std::string peer_verify =
          parsed.tls ? peer_verify_or_empty(cached->client) : std::string();
#else
      const std::string peer_verify;
#endif
      // Drop the cached client: after a failed request libuvcpp's handle
      // cannot be reconnected, and the next request starts from a clean
      // context.
      cached.reset();
      error = "server request failed (" + std::to_string(status) + ")";
      tlog("send_error=" + std::to_string(status) + " (" +
           net::transport_reason(status) +
           (peer_verify.empty() ? std::string()
                                : ", verify=" + log_token(peer_verify, 64)) +
           ")" +
           (fresh_connection ? std::string(" on a fresh connection")
                             : std::string(", retrying on a fresh one")));
      if (fresh_connection) return false;
      continue;
    }
    cached->last_used = steady_clock::now();
    http_status = static_cast<int>(completion->response->status_code);
    body = completion->response->body.to_string();
    result.status = http_status;
    result.body = body;
    result.body_code = extract_body_code(body);
    result.retry_after =
        parse_retry_after(completion->response->get_header("retry-after"));
    tlog("http_status=" + std::to_string(http_status) + " request_ok");
    error.clear();
    return true;
  }
  if (error.empty()) error = "server request failed";
  return false;
}

bool directory_http_execute(const directory_http_request& request,
                            std::string& body, int& http_status,
                            std::string& error) {
  directory_http_result result;
  if (!directory_http_execute(request, result, error)) {
    body.clear();
    http_status = 0;
    return false;
  }
  body = std::move(result.body);
  http_status = result.status;
  return true;
}

}  // namespace molink
