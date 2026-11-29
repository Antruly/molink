// check() end-to-end against a local HTTP server serving the same fake GitHub
// response the pure parser tests use. This exercises URL parsing, the request,
// the JSON parsing and asset selection together, without touching GitHub.
//
// apply() is deliberately never called: downloading and installing a real
// artifact is not something a unit test may do.
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <string>
#include <utility>

#include "update_service.h"

#if !defined(_WIN32)
#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>

#include <atomic>
#include <thread>
#endif

namespace {

int checks = 0;
int failures = 0;

void expect(bool value, const std::string& description) {
  ++checks;
  if (value) return;
  ++failures;
  std::fprintf(stderr, "FAIL: %s\n", description.c_str());
}

void expect_eq(const std::string& actual, const std::string& expected,
               const std::string& description) {
  ++checks;
  if (actual == expected) return;
  ++failures;
  std::fprintf(stderr, "FAIL: %s\n  expected: [%s]\n  actual:   [%s]\n",
               description.c_str(), expected.c_str(), actual.c_str());
}

std::string read_file(const std::string& path) {
  std::ifstream in(path, std::ios::binary);
  if (!in) return std::string();
  return std::string(std::istreambuf_iterator<char>(in),
                     std::istreambuf_iterator<char>());
}

#if !defined(_WIN32)
/// Minimal HTTP/1.1 server: one 200 response per accepted connection.
class mini_http_server {
 public:
  explicit mini_http_server(std::string body, std::string redirect_to = {})
      : body_(std::move(body)), redirect_to_(std::move(redirect_to)) {
    fd_ = ::socket(AF_INET, SOCK_STREAM, 0);
    if (fd_ < 0) return;
    int enable = 1;
    ::setsockopt(fd_, SOL_SOCKET, SO_REUSEADDR, &enable, sizeof(enable));
    sockaddr_in address{};
    address.sin_family = AF_INET;
    address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    address.sin_port = 0;
    if (::bind(fd_, reinterpret_cast<sockaddr*>(&address), sizeof(address)) !=
        0) {
      ::close(fd_);
      fd_ = -1;
      return;
    }
    socklen_t length = sizeof(address);
    if (::getsockname(fd_, reinterpret_cast<sockaddr*>(&address), &length) !=
        0) {
      ::close(fd_);
      fd_ = -1;
      return;
    }
    port_ = ntohs(address.sin_port);
    if (::listen(fd_, 4) != 0) {
      ::close(fd_);
      fd_ = -1;
      return;
    }
    thread_ = std::thread([this] { serve(); });
  }

  ~mini_http_server() { stop(); }

  bool ok() const { return fd_ >= 0 && port_ > 0; }
  int port() const { return port_; }

 private:
  void serve() {
    while (!stopping_.load()) {
      const int client = ::accept(fd_, nullptr, nullptr);
      if (client < 0) return;
      char request[4096];
      std::string received;
      while (received.find("\r\n\r\n") == std::string::npos) {
        const ssize_t got = ::read(client, request, sizeof(request));
        if (got <= 0) break;
        received.append(request, static_cast<std::size_t>(got));
        if (received.size() > 16384) break;
      }
      const std::string response =
          redirect_to_.empty()
              ? "HTTP/1.1 200 OK\r\n"
                "Content-Type: application/json\r\n"
                "Content-Length: " + std::to_string(body_.size()) +
                    "\r\nConnection: close\r\n\r\n" + body_
              : "HTTP/1.1 302 Found\r\n"
                "Location: " + redirect_to_ +
                    "\r\nContent-Length: 0\r\nConnection: close\r\n\r\n";
      std::size_t written = 0;
      while (written < response.size()) {
        const ssize_t sent = ::write(client, response.data() + written,
                                     response.size() - written);
        if (sent <= 0) break;
        written += static_cast<std::size_t>(sent);
      }
      ::close(client);
    }
  }

  void stop() {
    if (stopping_.exchange(true)) return;
    if (fd_ >= 0) {
      ::shutdown(fd_, SHUT_RDWR);
      ::close(fd_);
      fd_ = -1;
    }
    if (thread_.joinable()) thread_.join();
  }

  std::string body_;
  std::string redirect_to_;
  int fd_ = -1;
  int port_ = 0;
  std::atomic<bool> stopping_{false};
  std::thread thread_;
};
#endif

molink::update_settings linux_settings(const std::string& current) {
  molink::update_settings settings;
  settings.current_version = current;
  settings.env.platform = molink::update::platform_kind::linux_os;
  settings.env.arch = "x64";
  settings.env.appimage = true;
  settings.core_path = "/tmp/molink-core";
  settings.appimage_path = "/tmp/moLink.AppImage";
  settings.request_exit = [] {};
  return settings;
}

void test_check_against_fake_github() {
#if defined(_WIN32)
  std::printf("update_service: skipped on Windows (POSIX test server)\n");
  std::exit(77);
#else
  std::string path = MOLINK_UPDATE_TEST_DATA_DIR;
  path += "/github_release_v0.12.36.json";
  const std::string fixture = read_file(path);
  expect(!fixture.empty(), "the fake release fixture is readable");

  mini_http_server server(fixture);
  expect(server.ok(), "the local release server started");
  if (!server.ok()) return;
  const std::string url =
      "http://127.0.0.1:" + std::to_string(server.port()) + "/latest.json";
  molink::update_service::set_release_api_url_for_tests(url);

  {
    molink::update_service updater(linux_settings("0.12.35"));
    const molink::update_result result = updater.check_blocking();
    expect(result == molink::update_result::ok,
           "check() reports an update for an older build");
    const molink::update_snapshot state = updater.snapshot();
    expect(state.update_available, "the state says an update is available");
    expect_eq(state.current, "0.12.35", "the current version is reported");
    expect_eq(state.latest, "0.12.36", "the latest version comes from tag_name");
    expect_eq(state.asset.name, "moLink-0.12.36-x86_64.AppImage",
              "check() selected the AppImage artifact");
    expect(state.asset.size == 104857607ull,
           "the selected asset keeps its size");
    expect(state.asset.digest.rfind("sha256:", 0) == 0,
           "the selected asset keeps its digest");
    expect_eq(molink::update_phase_name(state.phase), "idle",
              "a successful check returns to idle");
    expect(state.error_code.empty(), "a successful check has no error code");
  }

  {
    molink::update_service updater(linux_settings("0.12.36"));
    const molink::update_result result = updater.check_blocking();
    expect(result == molink::update_result::up_to_date,
           "check() reports up_to_date for the same version");
    const molink::update_snapshot state = updater.snapshot();
    expect(!state.update_available, "the state says no update is available");
    expect(state.asset_index == -1, "no artifact is selected when current");
  }

  {
    // GitHub serves the release JSON on api.github.com but the asset on
    // release-assets.githubusercontent.com; its redirect is cross-origin.
    // Two local servers reproduce that, and the manual redirect loop must
    // follow it.
    mini_http_server target(fixture);
    expect(target.ok(), "the redirect target server started");
    if (target.ok()) {
      const std::string location =
          "http://127.0.0.1:" + std::to_string(target.port()) + "/latest.json";
      mini_http_server redirector(std::string(), location);
      expect(redirector.ok(), "the redirecting server started");
      if (redirector.ok()) {
        molink::update_service::set_release_api_url_for_tests(
            "http://127.0.0.1:" + std::to_string(redirector.port()) +
            "/latest.json");
        molink::update_service updater(linux_settings("0.12.35"));
        expect(updater.check_blocking() == molink::update_result::ok,
               "check() follows a cross-origin redirect");
        expect_eq(updater.snapshot().latest, "0.12.36",
                  "the redirected response is parsed");
      }
    }
    molink::update_service::set_release_api_url_for_tests(url);
  }

  {
    molink::update_service::set_release_api_url_for_tests(
        "http://127.0.0.1:1/latest.json");
    molink::update_service updater(linux_settings("0.12.35"));
    const molink::update_result result = updater.check_blocking();
    expect(result == molink::update_result::network,
           "a refused connection is a network failure");
    const molink::update_snapshot state = updater.snapshot();
    expect_eq(state.error_code, "network",
              "the network failure is reported as network");
    expect_eq(molink::update_phase_name(state.phase), "error",
              "a network failure reaches the error phase");
  }
#endif
}

}  // namespace

int main() {
  test_check_against_fake_github();
  std::printf("update_service: %d checks, %d failures\n", checks, failures);
  return failures == 0 ? 0 : 1;
}
