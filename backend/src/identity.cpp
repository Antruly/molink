#include "identity.h"

#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <random>
#include <string>

#include "config.h"
#include "platform/config_dir.h"
#include "platform/paths.h"
#include "platform/private_file.h"
#include "util.h"

namespace molink {
namespace {

namespace fs = std::filesystem;

std::string env(const char* name) {
  const char* value = std::getenv(name);
  return value != nullptr ? std::string(value) : std::string();
}

std::string make_device_id() {
  static const char kAlphabet[] = "ABCDEFGHJKMNPQRSTUVWXYZ23456789";
  static constexpr std::size_t kSize = sizeof(kAlphabet) - 1;
  std::random_device rd;
  std::string id;
  id.reserve(11);
  for (int group = 0; group < 3; ++group) {
    if (group != 0) id.push_back('-');
    for (int i = 0; i < 3; ++i) id.push_back(kAlphabet[rd() % kSize]);
  }
  return id;
}

bool read_file(const fs::path& path, std::string& out) {
  std::ifstream stream(path, std::ios::binary);
  if (!stream) return false;
  out.assign(std::istreambuf_iterator<char>(stream),
             std::istreambuf_iterator<char>());
  while (!out.empty() &&
         (out.back() == '\n' || out.back() == '\r' || out.back() == ' ')) {
    out.pop_back();
  }
  return !out.empty();
}

void write_file(const fs::path& path, const std::string& value) {
  std::error_code ec;
  fs::create_directories(path.parent_path(), ec);
  std::string ignored;
  platform::write_private_file(path_to_utf8(path), value + "\n", ignored);
}

}  // namespace

int load_lock_timeout_setting(int fallback) {
  const std::string dir = config_directory();
  if (dir.empty()) return fallback;
  std::string value;
  if (!read_file(fs::path(dir) / "lock_timeout", value)) return fallback;
  try {
    const int seconds = std::stoi(value);
    if (seconds < 0 || seconds > kMaxIdleLockSeconds) return fallback;
    return seconds;
  } catch (...) {
    return fallback;
  }
}

void save_lock_timeout_setting(int seconds) {
  const std::string dir = config_directory();
  if (dir.empty()) return;
  write_file(fs::path(dir) / "lock_timeout", std::to_string(seconds));
}

int load_port_setting(const std::string& name, int fallback) {
  const std::string dir = config_directory();
  if (dir.empty()) return fallback;
  std::string value;
  if (!read_file(fs::path(dir) / name, value)) return fallback;
  try {
    const int port = std::stoi(value);
    if (port < 1 || port > 65535) return fallback;
    return port;
  } catch (...) {
    return fallback;
  }
}

void save_port_setting(const std::string& name, int port) {
  const std::string dir = config_directory();
  if (dir.empty()) return;
  write_file(fs::path(dir) / name, std::to_string(port));
}

std::vector<std::string> load_banned_ips() {
  std::vector<std::string> ips;
  const std::string dir = config_directory();
  if (dir.empty()) return ips;
  std::ifstream stream(fs::path(dir) / "banned_ips");
  if (!stream) return ips;
  std::string line;
  while (std::getline(stream, line)) {
    while (!line.empty() &&
           (line.back() == '\r' || line.back() == ' ' || line.back() == '\t')) {
      line.pop_back();
    }
    if (!line.empty()) ips.push_back(line);
  }
  return ips;
}

void save_banned_ips(const std::vector<std::string>& ips) {
  const std::string dir = config_directory();
  if (dir.empty()) return;
  std::string content;
  for (const std::string& ip : ips) {
    if (ip.empty()) continue;
    content += ip;
    content.push_back('\n');
  }
  write_file(fs::path(dir) / "banned_ips", content);
}

std::string device_platform() {
  // One spelling for the wire, the diagnostics and the startup summary; the
  // path policy already knows which OS family this build targets.
  return platform::os_name(platform::host_os());
}

std::string config_directory() {
  // Tests and portable installs pin their own directory; everything else uses
  // the platform rule so one build never guesses another OS's layout.
  const std::string override_dir = env("MOLINK_CONFIG_DIR");
  if (!override_dir.empty()) return override_dir;
  return platform::config_directory();
}

device_identity load_identity(const core_config& config, std::string& err) {
  device_identity identity;
  identity.token = config.token;

  const std::string dir = config_directory();
  if (dir.empty()) {
    if (identity.token.empty()) identity.token = generate_token();
    identity.device_id = make_device_id();
    err = "cannot determine a configuration directory; identity is ephemeral";
    return identity;
  }

  const fs::path base(dir);
  std::error_code ec;
  fs::create_directories(base, ec);

  if (!read_file(base / "device_id", identity.device_id)) {
    identity.device_id = make_device_id();
    write_file(base / "device_id", identity.device_id);
  }

  if (identity.token.empty()) {
    if (!read_file(base / "token", identity.token)) {
      identity.token = generate_token();
      write_file(base / "token", identity.token);
    }
  }
  return identity;
}

}  // namespace molink
