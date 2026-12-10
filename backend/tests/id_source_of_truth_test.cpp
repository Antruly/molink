// Regression test: the device ID had three sources of truth.
//
// `/api/device` reported the identity generated on this machine (M2T-8YN-HPJ),
// `~/.config/molink/server.json` still held an old display id (64K-7CT-DNT)
// that no registration result had ever overwritten, and the home page showed
// the directory's display id (VEH-WR6-7YJ). Looking a device up by the id the
// UI printed therefore failed, because the directory only knows the ID it
// issued.
//
// The contract now: the directory's answer (register and every heartbeat) is
// written back to server.json at once, with the token and URL preserved, and
// one helper -- public_device_id() -- derives the value /api/device, the home
// page, the ready line and the logs all show. This test drives a real
// server_client against a scripted local directory and asserts:
//   - registration overwrites a stale server.json (atomically: tmp + rename);
//   - the public id reflects the new value and the old one is gone;
//   - a heartbeat that changes the display id is persisted as well;
//   - the token and URL in server.json survive the rewrite.

#if defined(__linux__) || defined(__APPLE__)

#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include <nlohmann/json.hpp>

#include "auth_state.h"
#include "server_client.h"
#include "settings.h"

namespace {

using namespace std::chrono_literals;
using nlohmann::json;

bool expect(bool condition, const std::string& message) {
  if (!condition) std::fprintf(stderr, "FAIL: %s\n", message.c_str());
  return condition;
}

// ---------------------------------------------------------------------------
// A local directory whose answers are consumed in order
// ---------------------------------------------------------------------------

struct scripted_answer {
  int status = 200;
  std::string body = "{}";
};

class fake_directory {
 public:
  explicit fake_directory(std::vector<scripted_answer> script)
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
      ::shutdown(fd_, SHUT_RDWR);
      ::close(fd_);
      fd_ = -1;
    }
    if (thread_.joinable()) thread_.join();
  }

  bool ok() const { return port_ > 0; }
  int port() const { return port_; }
  std::string url() const {
    return "http://127.0.0.1:" + std::to_string(port_);
  }
  int requests() const { return requests_.load(); }
  /// Paths seen so far, in order ("/v1/devices/register", ...). Guarded by
  /// the same mutex the answer script uses.
  std::vector<std::string> paths() {
    std::lock_guard<std::mutex> lock(mutex_);
    return paths_;
  }

 private:
  void accept_loop() {
    while (!stop_.load()) {
      const int connection = ::accept(fd_, nullptr, nullptr);
      if (connection < 0) return;
      serve(connection);
      ::close(connection);
    }
  }

  void serve(int connection) {
    std::string request;
    char buffer[4096];
    std::size_t header_end = std::string::npos;
    while (!stop_.load()) {
      const ssize_t count = ::recv(connection, buffer, sizeof(buffer), 0);
      if (count <= 0) return;
      request.append(buffer, static_cast<std::size_t>(count));
      if (header_end == std::string::npos) {
        header_end = request.find("\r\n\r\n");
        if (header_end != std::string::npos) {
          const std::size_t line_end = request.find("\r\n");
          const std::size_t space = request.find(' ', 4);
          std::string path = request.substr(
              space + 1, line_end == std::string::npos
                             ? std::string::npos
                             : line_end - space - 1);
          const std::size_t query = path.find('?');
          if (query != std::string::npos) path.resize(query);
          std::lock_guard<std::mutex> lock(mutex_);
          paths_.push_back(path);
        }
      }
      if (header_end != std::string::npos) break;
      if (request.size() > (1u << 20)) return;
    }
    if (stop_.load() || header_end == std::string::npos) return;

    scripted_answer answer;
    {
      std::lock_guard<std::mutex> lock(mutex_);
      const std::size_t index = requests_.load();
      if (index < script_.size()) answer = script_[index];
    }
    requests_.fetch_add(1);

    std::string head = "HTTP/1.1 " + std::to_string(answer.status) +
                       " X\r\nContent-Type: application/json\r\n"
                       "Content-Length: " +
                       std::to_string(answer.body.size()) +
                       "\r\nConnection: close\r\n\r\n";
    ::send(connection, head.data(), head.size(), MSG_NOSIGNAL);
    ::send(connection, answer.body.data(), answer.body.size(), MSG_NOSIGNAL);
  }

  std::mutex mutex_;
  std::vector<scripted_answer> script_;
  std::vector<std::string> paths_;
  std::atomic<int> requests_{0};
  std::atomic<bool> stop_{false};
  int fd_ = -1;
  int port_ = 0;
  std::thread thread_;
};

template <typename Predicate>
bool wait_until(Predicate predicate, std::chrono::milliseconds budget) {
  const auto deadline = std::chrono::steady_clock::now() + budget;
  while (std::chrono::steady_clock::now() < deadline) {
    if (predicate()) return true;
    std::this_thread::sleep_for(20ms);
  }
  return predicate();
}

std::filesystem::path credentials_file(const std::string& dir) {
  return std::filesystem::path(dir) / "server.json";
}

json read_credentials(const std::string& dir) {
  std::ifstream in(credentials_file(dir), std::ios::binary);
  json document;
  if (in) {
    try {
      in >> document;
    } catch (...) {
    }
  }
  return document;
}

bool write_credentials(const std::string& dir, const json& document) {
  std::ofstream out(credentials_file(dir), std::ios::binary | std::ios::trunc);
  if (!out) return false;
  out << document.dump(2) << "\n";
  return static_cast<bool>(out);
}

std::string read_text(const std::filesystem::path& path) {
  std::ifstream in(path, std::ios::binary);
  return std::string(std::istreambuf_iterator<char>(in),
                     std::istreambuf_iterator<char>());
}

struct temp_config_dir {
  std::string path;
  temp_config_dir() {
    char name[] = "/tmp/molink-id-source-XXXXXX";
    const char* made = ::mkdtemp(name);
    if (made != nullptr) path = made;
  }
  ~temp_config_dir() {
    if (path.empty()) return;
    ::unsetenv("MOLINK_CONFIG_DIR");
    std::error_code ignored;
    std::filesystem::remove_all(path, ignored);
  }
};

// ---------------------------------------------------------------------------
// The helper itself
// ---------------------------------------------------------------------------

bool test_public_device_id() {
  bool ok = true;

  ok = expect(molink::format_device_display_id("VEHWR67YJ") == "VEH-WR6-7YJ",
              "a 9-character id is grouped 3-3-3") &&
       ok;
  ok = expect(molink::format_device_display_id("VEH-WR6-7YJ") ==
                  "VEH-WR6-7YJ",
              "an already formatted id is unchanged") &&
       ok;
  ok = expect(molink::format_device_display_id("M2T-8YN-HPJ") ==
                  "M2T-8YN-HPJ",
              "a local identity keeps its dashes") &&
       ok;
  ok = expect(molink::format_device_display_id("") == std::string() &&
                  molink::format_device_display_id("short") == "short",
              "anything that is not 9 characters is returned unchanged") &&
       ok;

  molink::server_status registered;
  registered.registered = true;
  registered.device_id = "VEHWR67YJ";
  registered.display_id = "VEH-WR6-7YJ";
  ok = expect(molink::public_device_id("M2T-8YN-HPJ", registered) ==
                  "VEH-WR6-7YJ",
              "a registered host shows the directory's display id") &&
       ok;

  molink::server_status registered_no_display = registered;
  registered_no_display.display_id.clear();
  ok = expect(molink::public_device_id("M2T-8YN-HPJ", registered_no_display) ==
                  "VEH-WR6-7YJ",
              "an older directory that omits display_id falls back to the "
              "grouped device id") &&
       ok;

  molink::server_status unregistered;
  unregistered.device_id = "VEHWR67YJ";
  unregistered.display_id = "VEH-WR6-7YJ";
  ok = expect(molink::public_device_id("M2T-8YN-HPJ", unregistered) ==
                  "M2T-8YN-HPJ",
              "the local identity is used until registration succeeds") &&
       ok;

  std::printf("public_device_id: all helper checks passed\n");
  return ok;
}

// ---------------------------------------------------------------------------
// Registration overwrites a stale server.json
// ---------------------------------------------------------------------------

bool test_registration_writes_back() {
  bool ok = true;
  temp_config_dir dir;
  if (dir.path.empty()) {
    std::fprintf(stderr, "FAIL: mkdtemp\n");
    return false;
  }
  ::setenv("MOLINK_CONFIG_DIR", dir.path.c_str(), 1);

  // The stale file the bug left behind: an old display id, never touched by
  // a registration result.
  const std::string old_display = "64K-7CT-DNT";
  const std::string stored_token = "stale-token-keep-me";
  const std::string directory_url = "http://127.0.0.1:1";
  write_credentials(dir.path,
                    json{{"url", directory_url},
                         {"device_id", "64K7CTDNT"},
                         {"display_id", old_display},
                         {"domain", "OLD-DOMAIN"},
                         {"domain_valid", true},
                         {"token", stored_token}});

  fake_directory server({scripted_answer{
      200,
      json{{"device_id", "VEHWR67YJ"},
           {"display_id", "VEH-WR6-7YJ"},
           {"token", "fresh-token"},
           {"domain", "56YC4VLRL"}}
          .dump()}});

  molink::app_settings settings;
  settings.server_enabled = true;
  settings.server_url = server.url();
  auto auth = std::make_shared<molink::auth_state>(settings);
  auto bound_port = std::make_shared<std::atomic<int>>(40123);
  molink::server_client client(auth, bound_port, "test-version");

  client.start();
  const bool registered = wait_until(
      [&client] { return client.status().registered; }, 8000ms);
  ok = expect(registered, "registration succeeds against the fake directory") &&
       ok;
  client.stop();

  const molink::server_status status = client.status();
  ok = expect(status.device_id == "VEHWR67YJ", "status carries the new id") &&
       ok;
  ok = expect(status.display_id == "VEH-WR6-7YJ",
              "status carries the new display id") &&
       ok;

  const json document = read_credentials(dir.path);
  ok = expect(document.value("display_id", std::string()) == "VEH-WR6-7YJ",
              "server.json holds the new display id, not the stale one") &&
       ok;
  ok = expect(document.value("device_id", std::string()) == "VEHWR67YJ",
              "server.json holds the new device id") &&
       ok;
  ok = expect(document.value("token", std::string()) == "fresh-token",
              "the registration token is stored") &&
       ok;
  ok = expect(document.value("url", std::string()) == server.url(),
              "the directory URL is stored") &&
       ok;
  ok = expect(document.value("domain", std::string()) == "56YC4VLRL",
              "the domain is stored") &&
       ok;

  // The /api/device expression is literally this call (see api.cpp), so
  // asserting it here asserts what the endpoint will answer.
  const std::string public_id =
      molink::public_device_id("M2T-8YN-HPJ", status);
  ok = expect(public_id == "VEH-WR6-7YJ",
              "/api/device would report the directory display id: " +
                  public_id) &&
       ok;
  ok = expect(public_id != old_display && public_id != "64K7CTDNT" &&
                  public_id != "M2T-8YN-HPJ",
              "/api/device no longer reports a stale or local id") &&
       ok;

  // The on-disk file must not contain the stale value anywhere -- not only
  // as display_id.
  const std::string raw = read_text(credentials_file(dir.path));
  ok = expect(raw.find(old_display) == std::string::npos,
              "the stale display id is gone from server.json") &&
       ok;

  // Atomic replace: write_private_file() stages `<path>.tmp` and renames it.
  std::filesystem::path temporary = credentials_file(dir.path);
  temporary += ".tmp";
  ok = expect(!std::filesystem::exists(temporary),
              "no temporary file is left behind") &&
       ok;

  std::printf("registration: server.json display_id=%s\n",
              document.value("display_id", std::string()).c_str());
  return ok;
}

// ---------------------------------------------------------------------------
// A heartbeat that changes the display id is persisted too
// ---------------------------------------------------------------------------

bool test_heartbeat_writes_back() {
  bool ok = true;
  temp_config_dir dir;
  if (dir.path.empty()) {
    std::fprintf(stderr, "FAIL: mkdtemp\n");
    return false;
  }
  ::setenv("MOLINK_CONFIG_DIR", dir.path.c_str(), 1);

  fake_directory server({scripted_answer{
      200,
      json{{"device_id", "VEHWR67YJ"},
           {"display_id", "NEW-DSP-ID"},
           {"domain", "56YC4VLRL"},
           {"domain_valid", true}}
          .dump()}});

  // A restart reads this file; it says the host is already registered, so the
  // first loop heartbeats instead of registering again.
  const std::string stored_token = "token-that-must-survive";
  write_credentials(
      dir.path,
      json{{"url", server.url()},
           {"device_id", "VEHWR67YJ"},
           {"display_id", "OLD-DSP-ID"},
           {"domain", "56YC4VLRL"},
           {"domain_valid", true},
           {"token", stored_token}});

  molink::app_settings settings;
  settings.server_enabled = true;
  settings.server_url = server.url();
  auto auth = std::make_shared<molink::auth_state>(settings);
  auto bound_port = std::make_shared<std::atomic<int>>(40123);
  molink::server_client client(auth, bound_port, "test-version");

  client.start();
  const bool updated = wait_until(
      [&client] { return client.status().display_id == "NEW-DSP-ID"; },
      8000ms);
  client.stop();
  ok = expect(updated, "the heartbeat's display id reaches the status") && ok;

  const json document = read_credentials(dir.path);
  ok = expect(document.value("display_id", std::string()) == "NEW-DSP-ID",
              "the heartbeat's display id is persisted") &&
       ok;
  ok = expect(document.value("device_id", std::string()) == "VEHWR67YJ",
              "the device id is unchanged") &&
       ok;
  ok = expect(document.value("token", std::string()) == stored_token,
              "the stored token survives the rewrite") &&
       ok;
  ok = expect(document.value("url", std::string()) == server.url(),
              "the stored URL survives the rewrite") &&
       ok;

  const std::vector<std::string> seen = server.paths();
  ok = expect(!seen.empty() && seen.front() == "/v1/devices/heartbeat",
              "a restart heartbeats instead of registering") &&
       ok;

  std::printf("heartbeat: server.json display_id=%s\n",
              document.value("display_id", std::string()).c_str());
  return ok;
}

}  // namespace

int main() {
  if (!test_public_device_id()) return 1;
  if (!test_registration_writes_back()) return 1;
  if (!test_heartbeat_writes_back()) return 1;
  std::printf("id_source_of_truth: all checks passed\n");
  return 0;
}

#else

#include <cstdio>

int main() {
  std::printf("id_source_of_truth: skipped (POSIX only)\n");
  return 0;
}

#endif
