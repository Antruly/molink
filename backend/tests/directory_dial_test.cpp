// How the directory client words a failed connect.
//
// Issue #13: a host that could not reach its directory reported
// "could not connect to the server: no TLS session" for every failure --
// nothing listening, network unreachable, timeout, and a genuine handshake
// problem all read the same. The operator has to tell those apart from the
// status endpoint alone, so the classification lives in one place
// (net::describe_connect_failure) and both the directory client and the update
// client get their libuv wording from net::transport_reason.
//
// The first half asserts the mapping directly; the second half drives the real
// request path: a port with no listener must say "connection refused", and a
// peer that accepts the socket and closes it must be reported as a handshake
// that did not complete (not as a missing certificate store).

#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <string>
#include <thread>

#include <uv.h>

#include "net/directory_http.h"
#include "net/transport_reason.h"

#if !defined(_WIN32)

#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>

namespace {

int checks = 0;
int failures = 0;

void expect(bool value, const char* description) {
  ++checks;
  if (value) return;
  ++failures;
  std::fprintf(stderr, "FAIL: %s\n", description);
}

void expect_contains(const std::string& text, const char* needle,
                     const char* description) {
  ++checks;
  if (text.find(needle) != std::string::npos) return;
  ++failures;
  std::fprintf(stderr, "FAIL: %s (got \"%s\")\n", description, text.c_str());
}

void expect_missing(const std::string& text, const char* needle,
                    const char* description) {
  ++checks;
  if (text.find(needle) == std::string::npos) return;
  ++failures;
  std::fprintf(stderr, "FAIL: %s (got \"%s\")\n", description, text.c_str());
}

// ---------------------------------------------------------------------------
// The libuv status table, shared with the update client
// ---------------------------------------------------------------------------

void test_transport_reason() {
  using molink::net::transport_reason;
  expect(transport_reason(UV_ECONNREFUSED) == "connection refused",
         "ECONNREFUSED reads as connection refused");
  expect(transport_reason(UV_ETIMEDOUT) == "connection timed out",
         "ETIMEDOUT reads as a timeout");
  expect(transport_reason(UV_ENETUNREACH) == "network unreachable",
         "ENETUNREACH reads as network unreachable");
  expect(transport_reason(UV_EHOSTUNREACH) == "host unreachable",
         "EHOSTUNREACH reads as host unreachable");
  expect(transport_reason(UV_EOF) == "connection closed",
         "EOF reads as a closed connection");
  // No table entry and no strerror text must still identify the number.
  expect_contains(transport_reason(-9999), "9999",
                  "an unmapped status still carries its number");
}

// ---------------------------------------------------------------------------
// Connect-failure classification
// ---------------------------------------------------------------------------

void test_describe_connect_failure() {
  using molink::net::describe_connect_failure;
  const std::string no_session = "no TLS session";

  // A refused connect never created a TLS session; libuvcpp still reports
  // "no TLS session", which used to be the whole message.
  const std::string refused =
      describe_connect_failure(UV_ECONNREFUSED, no_session, true);
  expect_contains(refused, "connection refused",
                  "a refused TLS connect reports the refusal");
  expect_missing(refused, "no TLS session",
                 "a refused TLS connect does not blame the TLS session");

  expect_contains(describe_connect_failure(UV_ENETUNREACH, no_session, true),
                  "network unreachable",
                  "an unreachable network is reported as such");
  expect_contains(describe_connect_failure(UV_ETIMEDOUT, no_session, true),
                  "timed out", "a connect timeout is reported as such");

  // A certificate that does not verify is a TLS failure with its own reason.
  const std::string cert = describe_connect_failure(
      0, "unable to get local issuer certificate", true);
  expect_contains(cert, "certificate check failed",
                  "a verification failure is named as one");
  expect_contains(cert, "unable to get local issuer certificate",
                  "the OpenSSL reason survives into the message");

  // TCP connected but the handshake did not finish.
  const std::string handshake = describe_connect_failure(0, no_session, true);
  expect_contains(handshake, "TLS handshake did not complete",
                  "a missing session after connect reads as a handshake");
  expect_contains(describe_connect_failure(UV_EPROTO, no_session, true),
                  "TLS handshake did not complete",
                  "a protocol error during the handshake reads as one");
  // libuvcpp leaves the verification text empty when the peer hangs up, so the
  // transport reason must carry the word "handshake" instead of reading like a
  // bare connection loss.
  const std::string hung_up = describe_connect_failure(UV_EOF, "", true);
  expect_contains(hung_up, "TLS handshake failed",
                  "a peer that hangs up is reported as a failed handshake");
  expect_contains(hung_up, "connection closed",
                  "the transport reason survives into the handshake message");

  // Plain http has no handshake to blame.
  expect_contains(describe_connect_failure(UV_ECONNRESET, "", false),
                  "connection reset by peer",
                  "a plain-http reset is reported as a reset");
  expect(describe_connect_failure(0, "", false) ==
             "could not connect to the server",
         "a bare failure keeps the short form");
}

// ---------------------------------------------------------------------------
// Real request path
// ---------------------------------------------------------------------------

/// Bind a TCP port, read its number, and release it so a later connect is
/// refused. The kernel does not hand the same ephemeral port out again within
/// the test, which keeps the refused case deterministic.
int closed_port() {
  const int fd = ::socket(AF_INET, SOCK_STREAM, 0);
  if (fd < 0) return 0;
  sockaddr_in addr{};
  addr.sin_family = AF_INET;
  addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  addr.sin_port = 0;
  if (::bind(fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != 0) {
    ::close(fd);
    return 0;
  }
  socklen_t len = sizeof(addr);
  if (::getsockname(fd, reinterpret_cast<sockaddr*>(&addr), &len) != 0) {
    ::close(fd);
    return 0;
  }
  ::close(fd);
  return ntohs(addr.sin_port);
}

/// A listener that accepts a connection and closes it without speaking TLS.
class closing_listener {
 public:
  closing_listener() = default;
  ~closing_listener() { stop(); }

  bool start() {
    fd_ = ::socket(AF_INET, SOCK_STREAM, 0);
    if (fd_ < 0) return false;
    int on = 1;
    ::setsockopt(fd_, SOL_SOCKET, SO_REUSEADDR, &on, sizeof(on));
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    addr.sin_port = 0;
    if (::bind(fd_, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != 0) {
      return false;
    }
    if (::listen(fd_, 8) != 0) return false;
    socklen_t len = sizeof(addr);
    if (::getsockname(fd_, reinterpret_cast<sockaddr*>(&addr), &len) != 0) {
      return false;
    }
    port_ = ntohs(addr.sin_port);
    thread_ = std::thread([this] { run(); });
    return true;
  }

  void stop() {
    running_.store(false);
    if (fd_ >= 0) {
      ::shutdown(fd_, SHUT_RDWR);
      ::close(fd_);
      fd_ = -1;
    }
    if (thread_.joinable()) thread_.join();
  }

  int port() const { return port_; }

 private:
  void run() {
    while (running_.load()) {
      const int client = ::accept(fd_, nullptr, nullptr);
      if (client < 0) return;
      // No TLS: the client sends a ClientHello into a closed socket.
      ::close(client);
    }
  }

  int fd_ = -1;
  int port_ = 0;
  std::atomic<bool> running_{true};
  std::thread thread_;
};

std::string request_error(const std::string& url, int timeout_ms) {
  molink::directory_http_request request;
  request.url = url;
  request.path = "/v1/health";
  request.timeout_ms = timeout_ms;
  molink::directory_http_result result;
  std::string error;
  const bool ok = molink::directory_http_execute(request, result, error);
  if (ok) return "<unexpected success>";
  return error;
}

void test_live_refused() {
  const int port = closed_port();
  expect(port > 0, "a closed port was obtained");
  if (port <= 0) return;
  const std::string error =
      request_error("https://127.0.0.1:" + std::to_string(port), 1500);
  expect_contains(error, "connection refused",
                  "a real refused connect reports connection refused");
  expect_missing(error, "no TLS session",
                 "a real refused connect does not report a TLS session");
}

void test_live_handshake() {
  closing_listener listener;
  expect(listener.start(), "the plain-TCP listener started");
  if (listener.port() <= 0) return;
  const std::string error =
      request_error("https://127.0.0.1:" + std::to_string(listener.port()),
                    1500);
  listener.stop();
  expect_contains(error, "TLS handshake failed",
                  "a peer that closes mid-handshake reports the handshake");
  expect_missing(error, "no TLS session", "the session wording is gone");
}

/// A plain-HTTP directory that answers the first request on a keep-alive
/// connection and then closes it. The client keeps the pooled connection, so
/// the next request is written into a socket the peer already tore down —
/// the exact shape of the `-104` seen when the directory restarted. A GET must
/// recover on a fresh connection; a POST must not be replayed.
class droppy_directory {
 public:
  explicit droppy_directory(std::string body) : body_(std::move(body)) {}

  bool start() {
    fd_ = ::socket(AF_INET, SOCK_STREAM, 0);
    if (fd_ < 0) return false;
    int on = 1;
    ::setsockopt(fd_, SOL_SOCKET, SO_REUSEADDR, &on, sizeof(on));
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    addr.sin_port = 0;
    if (::bind(fd_, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != 0) {
      return false;
    }
    if (::listen(fd_, 8) != 0) return false;
    socklen_t len = sizeof(addr);
    if (::getsockname(fd_, reinterpret_cast<sockaddr*>(&addr), &len) != 0) {
      return false;
    }
    port_ = ntohs(addr.sin_port);
    thread_ = std::thread([this] { run(); });
    return true;
  }

  void stop() {
    running_.store(false);
    if (fd_ >= 0) {
      ::shutdown(fd_, SHUT_RDWR);
      ::close(fd_);
      fd_ = -1;
    }
    if (thread_.joinable()) thread_.join();
  }

  int port() const { return port_; }
  int requests() const { return requests_.load(); }

 private:
  void run() {
    while (running_.load()) {
      const int client = ::accept(fd_, nullptr, nullptr);
      if (client < 0) return;
      std::string request;
      char buffer[2048];
      while (request.find("\r\n\r\n") == std::string::npos) {
        const ssize_t count = ::recv(client, buffer, sizeof(buffer), 0);
        if (count <= 0) break;
        request.append(buffer, static_cast<std::size_t>(count));
      }
      ++requests_;
      const std::string head =
          "HTTP/1.1 200 OK\r\nContent-Type: application/json\r\n"
          "Content-Length: " +
          std::to_string(body_.size()) + "\r\nConnection: keep-alive\r\n\r\n";
      ::send(client, head.data(), head.size(), MSG_NOSIGNAL);
      ::send(client, body_.data(), body_.size(), MSG_NOSIGNAL);
      // Tear the connection down without a FIN handshake the client can
      // observe before it writes the next request.
      linger reset{};
      reset.l_onoff = 1;
      reset.l_linger = 0;
      ::setsockopt(client, SOL_SOCKET, SO_LINGER, &reset, sizeof(reset));
      ::close(client);
    }
  }

  std::string body_;
  int fd_ = -1;
  int port_ = 0;
  std::atomic<bool> running_{true};
  std::atomic<int> requests_{0};
  std::thread thread_;
};

// A GET on a pooled connection the peer reset must transparently reconnect and
// succeed; the old code reported `server request failed (-104)` and left the
// registration/heartbeat to wait out its backoff.
void test_live_stale_connection_retry() {
  droppy_directory directory("{\"ok\":true}");
  expect(directory.start(), "the droppy directory started");
  if (directory.port() <= 0) return;
  const std::string url = "http://127.0.0.1:" + std::to_string(directory.port());

  molink::directory_http_request request;
  request.url = url;
  request.path = "/v1/connect/pending";
  request.timeout_ms = 2000;
  std::string error;
  molink::directory_http_result result;
  const bool first = molink::directory_http_execute(request, result, error);
  expect(first, "the first request succeeds");
  if (!first) std::fprintf(stderr, "  first error: %s\n", error.c_str());
  expect(result.status == 200, "the first response is 200");
  // The pooled connection is now dead from the peer's side; the second request
  // must not surface the reset to the caller.
  molink::directory_http_result second_result;
  error.clear();
  const bool second =
      molink::directory_http_execute(request, second_result, error);
  directory.stop();
  expect(second, "a stale pooled connection is retried");
  if (!second) std::fprintf(stderr, "  retry error: %s\n", error.c_str());
  expect(second_result.status == 200, "the retried request gets a 200");
  expect(second_result.body == "{\"ok\":true}", "the retried body is intact");
  expect(directory.requests() >= 2, "the retry opened a fresh connection");
}

// ---------------------------------------------------------------------------
// registration path used to log `server request failed (-104)` and nothing
// else, so a directory restart and a dead network looked the same.
void test_request_failure_wording() {
  using molink::net::describe_request_failure;
  using molink::net::stale_connection_status;
  expect(describe_request_failure(UV_ECONNRESET) ==
             "server request failed: connection reset by peer (-104)",
         "a reset names the cause and keeps the number");
  expect_contains(describe_request_failure(UV_EPIPE), "broken pipe",
                  "a broken pipe names the cause");
  expect(describe_request_failure(0) == "server request failed",
         "a bare request failure keeps the short form");
  expect(stale_connection_status(UV_ECONNRESET),
         "ECONNRESET is a stale pooled connection");
  expect(stale_connection_status(UV_EPIPE), "EPIPE is a stale connection");
  expect(!stale_connection_status(UV_ETIMEDOUT),
         "a timeout is not a stale connection");
  expect(!stale_connection_status(UV_ECONNREFUSED),
         "a refusal happens before a connection exists");
}

// A CA path that cannot be read is a local configuration problem; reporting
// it as a network failure sends the operator to the wrong machine.
void test_live_missing_ca() {
  molink::directory_http_request request;
  request.url = "https://127.0.0.1:1";
  request.path = "/v1/devices/register";
  request.post = true;
  request.payload = "{}";
  request.ca_path = "/nonexistent/molink-directory-ca.pem";
  request.timeout_ms = 1500;
  molink::directory_http_result result;
  std::string error;
  const bool ok = molink::directory_http_execute(request, result, error);
  expect(!ok, "an unreadable CA file fails the request");
  expect_contains(error, "could not load the server CA file",
                  "an unreadable CA is named as one");
}

}  // namespace

int main() {
  test_transport_reason();
  test_describe_connect_failure();
  test_live_stale_connection_retry();
  test_request_failure_wording();
  test_live_refused();
  test_live_handshake();
  test_live_missing_ca();
  std::printf("%d checks, %d failures\n", checks, failures);
  return failures == 0 ? 0 : 1;
}

#else

int main() {
  std::printf("0 checks, 0 failures (POSIX-only test)\n");
  return 0;
}

#endif
