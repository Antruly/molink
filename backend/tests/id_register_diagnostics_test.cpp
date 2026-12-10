// Regression test for issue #157.
//
// A failed ID registration used to surface only as "not registered with the
// directory" from the p2p polling layer: no HTTP status, no directory error
// code and no way to tell a device limit from an invite problem. The transport
// now reports status/body_code/Retry-After, the registration path logs one
// structured line per attempt, and /api/server carries the same text.
//
// The test runs a local fake directory through the four answers a real one
// gives (200, 409 JSON, 500 text, timeout), checks the formatted log lines via
// an injected sink, and drives a real server_client through a 409 -> 200
// sequence to see /api/server's last_error appear and clear.

#if defined(__linux__) || defined(__APPLE__)

#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <memory>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include <nlohmann/json.hpp>

#include "auth_state.h"
#include "net/directory_http.h"
#include "net/id_register_diagnostics.h"
#include "server_client.h"
#include "server_status_json.h"
#include "settings.h"

namespace {

using namespace std::chrono_literals;

bool expect(bool condition, const std::string& message) {
  if (!condition) std::fprintf(stderr, "FAIL: %s\n", message.c_str());
  return condition;
}

// ---------------------------------------------------------------------------
// A scripted local directory
// ---------------------------------------------------------------------------

struct fake_response {
  int status = 200;
  std::string body = "{}";
  std::string retry_after;
  /// Accept the request and never answer; the client must time out.
  bool silent = false;
};

const char* reason_phrase(int status) {
  switch (status) {
    case 200:
      return "OK";
    case 409:
      return "Conflict";
    case 500:
      return "Internal Server Error";
    default:
      return "Error";
  }
}

class fake_directory {
 public:
  explicit fake_directory(std::vector<fake_response> script)
      : script_(std::move(script)) {
    fd_ = ::socket(AF_INET, SOCK_STREAM, 0);
    if (fd_ < 0) return;
    int one = 1;
    ::setsockopt(fd_, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    addr.sin_port = 0;
    if (::bind(fd_, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != 0 ||
        ::listen(fd_, 16) != 0) {
      ::close(fd_);
      fd_ = -1;
      return;
    }
    socklen_t length = sizeof(addr);
    if (::getsockname(fd_, reinterpret_cast<sockaddr*>(&addr), &length) != 0) {
      ::close(fd_);
      fd_ = -1;
      return;
    }
    port_ = ntohs(addr.sin_port);
    thread_ = std::thread([this] { accept_loop(); });
  }

  ~fake_directory() {
    stop_.store(true);
    if (fd_ >= 0) {
      // shutdown() wakes the blocked accept(); close() alone does not.
      ::shutdown(fd_, SHUT_RDWR);
      ::close(fd_);
      fd_ = -1;
    }
    if (thread_.joinable()) thread_.join();
  }

  bool ok() const { return port_ > 0; }
  int port() const { return port_; }
  int requests() const { return requests_.load(); }

 private:
  static std::size_t content_length(const std::string& headers) {
    std::string lower;
    lower.reserve(headers.size());
    for (char c : headers) {
      lower.push_back(
          static_cast<char>(std::tolower(static_cast<unsigned char>(c))));
    }
    const std::string key = "\r\ncontent-length:";
    const std::size_t at = lower.find(key);
    if (at == std::string::npos) return 0;
    const std::size_t start = at + key.size();
    const std::size_t end = lower.find("\r\n", start);
    if (end == std::string::npos) return 0;
    return static_cast<std::size_t>(
        std::strtoul(lower.substr(start, end - start).c_str(), nullptr, 10));
  }

  void accept_loop() {
    while (!stop_.load()) {
      const int connection = ::accept(fd_, nullptr, nullptr);
      if (connection < 0) return;
      serve(connection);
      ::close(connection);
    }
  }

  void serve(int connection) {
    timeval timeout{};
    timeout.tv_usec = 100 * 1000;
    ::setsockopt(connection, SOL_SOCKET, SO_RCVTIMEO, &timeout,
                 sizeof(timeout));

    std::string request;
    char buffer[4096];
    std::size_t header_end = std::string::npos;
    std::size_t body_needed = 0;
    while (!stop_.load()) {
      const ssize_t count = ::recv(connection, buffer, sizeof(buffer), 0);
      if (count < 0) continue;  // EAGAIN from SO_RCVTIMEO
      if (count == 0) return;
      request.append(buffer, static_cast<std::size_t>(count));
      if (header_end == std::string::npos) {
        header_end = request.find("\r\n\r\n");
        if (header_end != std::string::npos) {
          body_needed = content_length(request.substr(0, header_end + 4));
        }
      }
      if (header_end != std::string::npos &&
          request.size() >= header_end + 4 + body_needed) {
        break;
      }
      if (request.size() > (1u << 20)) return;
    }
    if (stop_.load() || header_end == std::string::npos) return;

    const std::size_t index = static_cast<std::size_t>(requests_.fetch_add(1));
    const fake_response& spec =
        script_[std::min(index, script_.size() - 1)];
    if (spec.silent) {
      while (!stop_.load()) std::this_thread::sleep_for(20ms);
      return;
    }

    std::string head = "HTTP/1.1 " + std::to_string(spec.status) + " " +
                       reason_phrase(spec.status) + "\r\n" +
                       "Content-Type: application/json\r\n" +
                       "Content-Length: " + std::to_string(spec.body.size()) +
                       "\r\n";
    if (!spec.retry_after.empty()) {
      head += "Retry-After: " + spec.retry_after + "\r\n";
    }
    head += "Connection: close\r\n\r\n";
    ::send(connection, head.data(), head.size(), MSG_NOSIGNAL);
    ::send(connection, spec.body.data(), spec.body.size(), MSG_NOSIGNAL);
  }

  std::vector<fake_response> script_;
  int fd_ = -1;
  int port_ = 0;
  std::thread thread_;
  std::atomic<bool> stop_{false};
  std::atomic<int> requests_{0};
};

// ---------------------------------------------------------------------------
// Transport: the four answers fill status/body_code/Retry-After
// ---------------------------------------------------------------------------

bool test_transport_result() {
  bool ok = true;

  {
    fake_directory server({fake_response{200, "{\"ok\":true}", "", false}});
    molink::directory_http_request request;
    request.post = true;
    request.url = "http://127.0.0.1:" + std::to_string(server.port());
    request.path = "/v1/devices/register";
    request.payload = "{\"token\":\"SECRET\",\"invite\":\"ABC\"}";
    request.timeout_ms = 3000;
    std::string error;
    molink::directory_http_result result;
    const bool executed = molink::directory_http_execute(request, result, error);
    ok = expect(executed, "200: request should succeed") && ok;
    ok = expect(result.status == 200, "200: status") && ok;
    ok = expect(result.body == "{\"ok\":true}", "200: body") && ok;
    ok = expect(result.body_code == "{\"ok\":true}",
                "200: body_code falls back to the snippet") &&
         ok;
    ok = expect(result.retry_after == 0, "200: no Retry-After") && ok;
    std::printf("transport 200: status=%d code=%s\n", result.status,
                result.body_code.c_str());
  }

  {
    fake_directory server(
        {fake_response{409, "{\"code\":\"device_limit\"}", "30", false}});
    molink::directory_http_request request;
    request.post = true;
    request.url = "http://127.0.0.1:" + std::to_string(server.port());
    request.path = "/v1/devices/register";
    request.payload = "{}";
    request.timeout_ms = 3000;
    std::string error;
    molink::directory_http_result result;
    const bool executed = molink::directory_http_execute(request, result, error);
    ok = expect(executed, "409: response should be returned") && ok;
    ok = expect(result.status == 409, "409: status") && ok;
    ok = expect(result.body_code == "device_limit", "409: body_code") && ok;
    ok = expect(result.retry_after == 30, "409: Retry-After") && ok;
    std::printf("transport 409: status=%d code=%s retry_in=%ds\n", result.status,
                result.body_code.c_str(), result.retry_after);
  }

  {
    fake_directory server(
        {fake_response{500,
                       "upstream failure token=SUPERSECRET invite=HIDDEN42\n"
                       "second line",
                       "", false}});
    molink::directory_http_request request;
    request.post = true;
    request.url = "http://127.0.0.1:" + std::to_string(server.port());
    request.path = "/v1/devices/register";
    request.payload = "{}";
    request.timeout_ms = 3000;
    std::string error;
    molink::directory_http_result result;
    const bool executed = molink::directory_http_execute(request, result, error);
    ok = expect(executed, "500: response should be returned") && ok;
    ok = expect(result.status == 500, "500: status") && ok;
    ok = expect(!result.body_code.empty(), "500: body_code non-empty") && ok;
    ok = expect(result.body_code.find("SUPERSECRET") == std::string::npos,
                "500: token redacted") &&
         ok;
    ok = expect(result.body_code.find("HIDDEN42") == std::string::npos,
                "500: invite redacted") &&
         ok;
    ok = expect(result.body_code.size() <= 120, "500: snippet truncated") && ok;
    std::printf("transport 500: status=%d code=%s\n", result.status,
                result.body_code.c_str());
  }

  {
    fake_directory server({fake_response{0, "", "", true}});
    molink::directory_http_request request;
    request.post = true;
    request.url = "http://127.0.0.1:" + std::to_string(server.port());
    request.path = "/v1/devices/register";
    request.payload = "{}";
    request.timeout_ms = 250;
    std::string error;
    molink::directory_http_result result;
    const bool executed = molink::directory_http_execute(request, result, error);
    ok = expect(!executed, "timeout: request should fail") && ok;
    ok = expect(result.status == 0, "timeout: no HTTP status") && ok;
    ok = expect(result.body_code.empty(), "timeout: no body code") && ok;
    ok = expect(error.find("timed out") != std::string::npos,
                "timeout: error text") &&
         ok;
    std::printf("transport timeout: status=%d error=%s\n", result.status,
                error.c_str());
  }

  return ok;
}

// ---------------------------------------------------------------------------
// Formatted lines and state, captured through the injectable sink
// ---------------------------------------------------------------------------

bool test_log_lines() {
  bool ok = true;
  std::vector<std::pair<bool, std::string>> lines;
  molink::id_register_diagnostics diagnostics(
      [&lines](bool warn, const std::string& line) {
        lines.emplace_back(warn, line);
      });

  molink::id_register_attempt failure;
  failure.transport_ok = true;
  failure.status = 409;
  failure.body_code = "device_limit";
  failure.retry_after = 30;
  diagnostics.fail(failure);
  diagnostics.fail(failure);
  diagnostics.fail(failure);

  ok = expect(lines.size() == 3, "three attempts log three lines") && ok;
  if (!lines.empty()) {
    ok = expect(lines.back().first, "failure line is a warning") && ok;
    ok = expect(
             lines.back().second ==
                 "id.register failed status=409 code=device_limit "
                 "retry_in=30s attempt=3",
             "failure line shape: " + lines.back().second) &&
         ok;
  }
  const molink::id_register_status failed = diagnostics.status();
  ok = expect(failed.consecutive_failures == 3, "failure counter") && ok;
  ok = expect(!failed.last_error.empty(), "last_error after failure") && ok;
  ok = expect(failed.last_error_at.size() == 20 &&
                  failed.last_error_at.back() == 'Z',
              "last_error_at is ISO-8601 UTC: " + failed.last_error_at) &&
       ok;
  std::printf("log warn: %s\n", failed.last_error.c_str());
  std::printf("log last_error_at: %s\n", failed.last_error_at.c_str());

  lines.clear();
  diagnostics.succeed("DEV-123", 200);
  ok = expect(lines.size() == 1 && !lines.front().first,
              "success logs one info line") &&
       ok;
  if (!lines.empty()) {
    ok = expect(lines.front().second ==
                    "id.register ok device=DEV-123 status=200 attempts=4",
                "success line shape: " + lines.front().second) &&
         ok;
    std::printf("log info: %s\n", lines.front().second.c_str());
  }
  const molink::id_register_status cleared = diagnostics.status();
  ok = expect(cleared.last_error.empty(), "last_error cleared on success") && ok;
  ok = expect(cleared.last_error_at.empty(), "last_error_at cleared") && ok;
  ok = expect(cleared.consecutive_failures == 0, "counter cleared") && ok;

  // A first-attempt success says attempts=1, matching the documented shape.
  std::vector<std::string> first;
  molink::id_register_diagnostics fresh(
      [&first](bool, const std::string& line) { first.push_back(line); });
  fresh.succeed("DEV-1", 200);
  ok = expect(!first.empty() &&
                  first.front() ==
                      "id.register ok device=DEV-1 status=200 attempts=1",
              "first-attempt success line") &&
       ok;

  // A transport failure has no HTTP status; the code says what happened and
  // the sanitized text names the actual cause.
  molink::id_register_attempt timeout;
  timeout.transport_ok = false;
  timeout.transport_error = "server request timed out";
  const std::string line =
      molink::id_register_diagnostics::format_failure(timeout, 1);
  ok = expect(line ==
                  "id.register failed status=0 code=timeout "
                  "reason=server_request_timed_out attempt=1",
              "timeout line shape: " + line) &&
       ok;

  // Issue #13: every transport failure used to collapse into code=network.
  const std::pair<const char*, const char*> classified[] = {
      {"could not connect to the server: connection refused", "refused"},
      {"could not connect to the server: network unreachable", "unreachable"},
      {"could not connect to the server: host unreachable", "unreachable"},
      {"could not connect to the server: the certificate check failed: "
       "unable to get local issuer certificate",
       "tls_cert"},
      {"could not connect to the server: the TLS handshake did not complete "
       "(check that the URL is https:// and the port really serves TLS)",
       "tls_handshake"},
      {"could not connect to the server: the TLS handshake failed: connection "
       "closed",
       "tls_handshake"},
  };
  for (const auto& item : classified) {
    molink::id_register_attempt failure;
    failure.transport_ok = false;
    failure.transport_error = item.first;
    const std::string text =
        molink::id_register_diagnostics::format_failure(failure, 2);
    const std::string expected = std::string(" code=") + item.second + " ";
    ok = expect(text.find(expected) != std::string::npos,
                std::string("failure classified as ") + item.second + ": " +
                    text) &&
         ok;
    ok = expect(text.find(" reason=") != std::string::npos,
                std::string("failure keeps its reason: ") + text) &&
         ok;
    ok = expect(text.find("attempt=2") != std::string::npos,
                std::string("attempt number stays last: ") + text) &&
         ok;
  }

  // A directory that answered keeps its own code and adds no transport reason.
  molink::id_register_attempt rejected;
  rejected.transport_ok = true;
  rejected.status = 409;
  rejected.body_code = "id_conflict";
  rejected.retry_after = 5;
  const std::string rejected_line =
      molink::id_register_diagnostics::format_failure(rejected, 3);
  ok = expect(rejected_line ==
                  "id.register failed status=409 code=id_conflict "
                  "retry_in=5s attempt=3",
              "answered failure keeps its own code: " + rejected_line) &&
       ok;

  return ok;
}

// ---------------------------------------------------------------------------
// The three transport failures an operator has to tell apart
// ---------------------------------------------------------------------------

// A missing/unreadable CA file, a certificate that does not chain to the
// configured CA, and a reset keep-alive connection all used to read as a
// generic network failure. Each has a different fix, so the pure classifier
// must name them.
bool test_transport_failure_mapping() {
  bool ok = true;
  struct case_ {
    const char* transport_error;
    const char* code;
  };
  const case_ cases[] = {
      // settings.server_ca points at a file that is gone or not a PEM.
      {"could not load the server CA file", "ca_missing"},
      // The Origin CA chain is not trusted: no CA file, or the wrong one.
      {"could not connect to the server: the certificate check failed: "
       "unable to get local issuer certificate",
       "tls_cert"},
      {"could not connect to the server: the certificate check failed: "
       "hostname mismatch",
       "tls_cert"},
      // The pooled keep-alive socket was already gone (directory restart).
      {"server request failed: connection reset by peer (-104)", "reset"},
      {"server request failed: broken pipe (-32)", "closed"},
  };
  for (const case_& item : cases) {
    molink::id_register_attempt attempt;
    attempt.transport_ok = false;
    attempt.transport_error = item.transport_error;
    const std::string line =
        molink::id_register_diagnostics::format_failure(attempt, 1);
    const std::string expected = std::string(" code=") + item.code + " ";
    ok = expect(line.find(expected) != std::string::npos,
                std::string("transport failure classified as ") + item.code +
                    ": " + line) &&
         ok;
    ok = expect(line.find("status=0") != std::string::npos,
                std::string("no HTTP status on a transport failure: ") + line) &&
         ok;
    std::printf("mapping: %s\n", line.c_str());
  }

  // A heartbeat failure is its own line: it must not inflate the registration
  // streak or overwrite last_error (the device id is still valid).
  std::vector<std::pair<bool, std::string>> lines;
  molink::id_register_diagnostics diagnostics(
      [&lines](bool warn, const std::string& line) {
        lines.emplace_back(warn, line);
      });
  diagnostics.heartbeat_failed(
      "server request failed: connection reset by peer (-104)");
  ok = expect(lines.size() == 1 && lines.front().first,
              "heartbeat failure is one warn line") &&
       ok;
  if (!lines.empty()) {
    ok = expect(lines.front().second.find("id.heartbeat failed") == 0,
                "heartbeat line prefix: " + lines.front().second) &&
         ok;
    ok = expect(lines.front().second.find("code=reset") !=
                    std::string::npos,
                "heartbeat reset classification: " + lines.front().second) &&
         ok;
    ok = expect(lines.front().second.find("reason=") != std::string::npos,
                "heartbeat keeps the reason: " + lines.front().second) &&
         ok;
  }
  ok = expect(diagnostics.status().consecutive_failures == 0,
              "heartbeat failure leaves the registration streak alone") &&
       ok;
  ok = expect(diagnostics.status().last_error.empty(),
              "heartbeat failure does not set last_error") &&
       ok;
  return ok;
}

// ---------------------------------------------------------------------------
// Real server_client: /api/server's last_error appears and then clears
// ---------------------------------------------------------------------------

template <typename Predicate>
bool wait_until(Predicate predicate, std::chrono::milliseconds budget) {
  const auto deadline = std::chrono::steady_clock::now() + budget;
  while (std::chrono::steady_clock::now() < deadline) {
    if (predicate()) return true;
    std::this_thread::sleep_for(20ms);
  }
  return predicate();
}

bool test_api_server_status() {
  namespace fs = std::filesystem;
  bool ok = true;

  char directory_template[] = "/tmp/molink-157-XXXXXX";
  const char* made = ::mkdtemp(directory_template);
  if (made == nullptr) {
    std::fprintf(stderr, "FAIL: mkdtemp\n");
    return false;
  }
  ::setenv("MOLINK_CONFIG_DIR", made, 1);

  fake_directory server(
      {fake_response{409, "{\"code\":\"device_limit\"}", "30", false},
       fake_response{200,
                     "{\"device_id\":\"DEV-123\",\"token\":\"secret-token\","
                     "\"display_id\":\"DEV-123\"}",
                     "", false}});

  molink::app_settings settings;
  settings.server_enabled = true;
  settings.server_url = "http://127.0.0.1:" + std::to_string(server.port());
  auto auth = std::make_shared<molink::auth_state>(settings);
  auto bound_port = std::make_shared<std::atomic<int>>(40123);
  molink::server_client client(auth, bound_port, "test-version");

  client.start();
  const bool failed = wait_until(
      [&client] { return client.status().consecutive_failures >= 1; }, 4000ms);
  ok = expect(failed, "registration should fail first") && ok;
  const molink::server_status failure = client.status();
  ok = expect(!failure.last_error.empty(), "last_error non-empty after 409") &&
       ok;
  ok = expect(failure.last_error.find("status=409") != std::string::npos,
              "last_error carries the status: " + failure.last_error) &&
       ok;
  ok = expect(failure.last_error.find("code=device_limit") !=
                  std::string::npos,
              "last_error carries the code: " + failure.last_error) &&
       ok;
  ok = expect(failure.last_error.find("retry_in=30s") != std::string::npos,
              "last_error carries Retry-After: " + failure.last_error) &&
       ok;
  ok = expect(!failure.last_error_at.empty(), "last_error_at non-empty") && ok;
  ok = expect(failure.consecutive_failures == 1, "one consecutive failure") &&
       ok;

  const nlohmann::json failed_json =
      molink::server_status_json(settings, failure);
  ok = expect(failed_json["last_error"].get<std::string>() ==
                  failure.last_error,
              "/api/server last_error matches") &&
       ok;
  ok = expect(failed_json["last_error_at"].get<std::string>() ==
                  failure.last_error_at,
              "/api/server last_error_at matches") &&
       ok;
  ok = expect(failed_json["consecutive_failures"].get<int>() == 1,
              "/api/server consecutive_failures") &&
       ok;
  std::printf("/api/server (failed): %s\n", failed_json.dump().c_str());

  client.reconfigure();
  const bool recovered = wait_until(
      [&client] {
        const molink::server_status status = client.status();
        return status.registered && status.consecutive_failures == 0 &&
               status.last_error.empty();
      },
      8000ms);
  ok = expect(recovered, "registration should recover") && ok;

  const molink::server_status success = client.status();
  ok = expect(success.last_error.empty(), "last_error cleared on success") && ok;
  ok = expect(success.last_error_at.empty(), "last_error_at cleared") && ok;
  ok = expect(success.consecutive_failures == 0, "counter cleared") && ok;
  ok = expect(success.registered, "registered after success") && ok;

  const nlohmann::json ok_json = molink::server_status_json(settings, success);
  ok = expect(ok_json["last_error"].get<std::string>().empty(),
              "/api/server last_error empty after success") &&
       ok;
  std::printf("/api/server (ok): %s\n", ok_json.dump().c_str());

  client.stop();
  ::unsetenv("MOLINK_CONFIG_DIR");
  std::error_code ignored;
  fs::remove_all(made, ignored);
  return ok;
}

}  // namespace

int main() {
  if (!test_transport_result()) return 1;
  if (!test_log_lines()) return 1;
  if (!test_transport_failure_mapping()) return 1;
  if (!test_api_server_status()) return 1;
  std::printf("id_register_diagnostics: all checks passed\n");
  return 0;
}

#else

#include <cstdio>

int main() {
  std::printf("SKIP: registration diagnostics test needs POSIX sockets\n");
  return 77;
}

#endif
