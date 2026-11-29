#include "update_logic.h"

#include <algorithm>
#include <cctype>
#include <cstdlib>
#include <sstream>

#include <nlohmann/json.hpp>

namespace molink {
namespace update {
namespace {

using json = nlohmann::json;

std::string lower_ascii(std::string value) {
  for (char& c : value) {
    c = static_cast<char>(
        std::tolower(static_cast<unsigned char>(c)));
  }
  return value;
}

bool ends_with(const std::string& value, const std::string& suffix) {
  return value.size() >= suffix.size() &&
         value.compare(value.size() - suffix.size(), suffix.size(), suffix) ==
             0;
}

bool contains(const std::string& value, const std::string& needle) {
  return value.find(needle) != std::string::npos;
}

bool is_hex_digit(char c) {
  return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') ||
         (c >= 'A' && c <= 'F');
}

struct version_parts {
  std::vector<long long> numbers;
  std::string prerelease;
};

version_parts split_version(const std::string& raw) {
  version_parts out;
  std::string value = raw;
  while (!value.empty() && (value.front() == 'v' || value.front() == 'V')) {
    value.erase(value.begin());
  }
  // Build metadata never affects ordering.
  const std::size_t plus = value.find('+');
  if (plus != std::string::npos) value.resize(plus);
  const std::size_t dash = value.find('-');
  if (dash != std::string::npos) {
    out.prerelease = value.substr(dash + 1);
    value.resize(dash);
  }
  std::size_t start = 0;
  while (start <= value.size()) {
    const std::size_t dot = value.find('.', start);
    const std::string piece =
        value.substr(start, dot == std::string::npos ? std::string::npos
                                                     : dot - start);
    long long number = 0;
    bool digits = !piece.empty();
    for (char c : piece) {
      if (c < '0' || c > '9') {
        digits = false;
        break;
      }
      // Clamp far-out components instead of overflowing.
      number = std::min<long long>(number * 10 + (c - '0'), 1000000000LL);
    }
    out.numbers.push_back(digits ? number : 0);
    if (dot == std::string::npos) break;
    start = dot + 1;
  }
  return out;
}

// One asset that satisfies the shape rules for a form, with the preference
// (architecture) expressed as a score so a missing exact match can still fall
// back to a same-family artifact.
struct candidate {
  int index = -1;
  int score = 0;
};

void consider(candidate& best, int index, int score) {
  if (index < 0) return;
  if (best.index < 0 || score > best.score) {
    best.index = index;
    best.score = score;
  }
}

}  // namespace

install_form detect_form(const runtime_environment& env) {
  if (env.android || env.platform == platform_kind::android_os) {
    return install_form::android_apk;
  }
  if (env.platform == platform_kind::macos_os || env.macos) {
    return install_form::macos_dmg;
  }
  if (env.platform == platform_kind::windows_os) {
    return env.windows_portable ? install_form::windows_portable
                                : install_form::windows_setup;
  }
  if (env.platform == platform_kind::linux_os) {
    if (env.appimage) return install_form::appimage;
    if (env.deb) return install_form::deb;
    if (env.rpm) return install_form::rpm;
  }
  return install_form::unknown;
}

int compare_versions(const std::string& left, const std::string& right) {
  const version_parts a = split_version(left);
  const version_parts b = split_version(right);
  const std::size_t count = std::max(a.numbers.size(), b.numbers.size());
  for (std::size_t i = 0; i < count; ++i) {
    const long long l = i < a.numbers.size() ? a.numbers[i] : 0;
    const long long r = i < b.numbers.size() ? b.numbers[i] : 0;
    if (l != r) return l < r ? -1 : 1;
  }
  // 1.0.0-rc1 < 1.0.0.
  if (a.prerelease.empty() != b.prerelease.empty()) {
    return a.prerelease.empty() ? 1 : -1;
  }
  if (a.prerelease != b.prerelease) return a.prerelease < b.prerelease ? -1 : 1;
  return 0;
}

std::string normalize_version(const std::string& tag) {
  std::string value = tag;
  while (!value.empty() && (value.front() == 'v' || value.front() == 'V')) {
    value.erase(value.begin());
  }
  return value;
}

bool is_newer(const std::string& candidate, const std::string& current) {
  return compare_versions(candidate, current) > 0;
}

bool parse_release_json(const std::string& text, std::string& tag,
                        std::vector<asset>& published_assets,
                        std::string& error) {
  published_assets.clear();
  tag.clear();
  // A 200-megabyte "release" is not a release, and parsing it would only make
  // the error path slower.
  if (text.size() > 8 * 1024 * 1024) {
    error = "release response is too large";
    return false;
  }
  json root = json::parse(text, nullptr, false);
  if (root.is_discarded() || !root.is_object()) {
    error = "release response is not valid JSON";
    return false;
  }
  if (root.contains("tag_name") && root["tag_name"].is_string()) {
    tag = root["tag_name"].get<std::string>();
  }
  if (tag.empty()) {
    error = "release has no tag_name";
    return false;
  }
  const auto assets = root.find("assets");
  if (assets == root.end() || !assets->is_array()) {
    error = "release has no asset list";
    return false;
  }
  for (const json& item : *assets) {
    if (!item.is_object()) continue;
    asset parsed;
    if (item.contains("name") && item["name"].is_string()) {
      parsed.name = item["name"].get<std::string>();
    }
    if (item.contains("browser_download_url") &&
        item["browser_download_url"].is_string()) {
      parsed.url = item["browser_download_url"].get<std::string>();
    }
    if (item.contains("url") && item["url"].is_string()) {
      parsed.api_url = item["url"].get<std::string>();
    }
    if (parsed.name.empty() || (parsed.url.empty() && parsed.api_url.empty())) {
      continue;
    }
    if (item.contains("size") && item["size"].is_number_unsigned()) {
      parsed.size = item["size"].get<std::uint64_t>();
    } else if (item.contains("size") && item["size"].is_number_integer()) {
      const long long value = item["size"].get<long long>();
      if (value > 0) parsed.size = static_cast<std::uint64_t>(value);
    }
    if (item.contains("digest") && item["digest"].is_string()) {
      parsed.digest = item["digest"].get<std::string>();
    }
    published_assets.push_back(std::move(parsed));
  }
  if (published_assets.empty()) {
    error = "release has no downloadable assets";
    return false;
  }
  return true;
}

const std::string& download_url(const asset& item) {
  return item.api_url.empty() ? item.url : item.api_url;
}

int select_asset(const std::vector<asset>& assets, install_form form,
                 const std::string& arch, bool windows_native_shell) {
  const std::string wanted_arch = lower_ascii(arch);
  candidate best;
  for (std::size_t i = 0; i < assets.size(); ++i) {
    const std::string name = lower_ascii(assets[i].name);
    const bool native = contains(name, "native");
    if (name.empty()) continue;
    switch (form) {
      case install_form::appimage:
        if (!ends_with(name, ".appimage")) continue;
        if (contains(name, "arm") || contains(name, "aarch64")) continue;
        consider(best, static_cast<int>(i),
                 contains(name, "x86_64") || contains(name, "amd64") ? 2 : 1);
        break;
      case install_form::deb:
        if (!ends_with(name, ".deb")) continue;
        if (contains(name, "arm") || contains(name, "aarch64")) continue;
        consider(best, static_cast<int>(i),
                 contains(name, "amd64") ? 2 : 1);
        break;
      case install_form::rpm:
        if (!ends_with(name, ".rpm")) continue;
        if (contains(name, "arm") || contains(name, "aarch64")) continue;
        consider(best, static_cast<int>(i),
                 contains(name, "x86_64") ? 2 : 1);
        break;
      case install_form::android_apk:
        if (!ends_with(name, ".apk")) continue;
        consider(best, static_cast<int>(i),
                 contains(name, "android") ? 2 : 1);
        break;
      case install_form::macos_dmg:
        if (!ends_with(name, ".dmg")) continue;
        if (wanted_arch == "arm64") {
          consider(best, static_cast<int>(i),
                   contains(name, "arm64") || contains(name, "aarch64") ? 2 : 1);
        } else {
          consider(best, static_cast<int>(i),
                   contains(name, "x64") || contains(name, "intel") ? 2 : 1);
        }
        break;
      case install_form::windows_setup:
        if (!ends_with(name, ".exe")) continue;
        if (!contains(name, "setup")) continue;
        if (wanted_arch == "x86") {
          if (!contains(name, "x86") && !contains(name, "win7")) continue;
          consider(best, static_cast<int>(i), 3);
        } else if (contains(name, "x64")) {
          // Exactly one package matches the running shell; the other would
          // replace e.g. the Direct2D shell with the WebView2 one.
          if (native != windows_native_shell) continue;
          consider(best, static_cast<int>(i), 3);
        }
        break;
      case install_form::windows_portable:
        if (wanted_arch == "x86") {
          if (!ends_with(name, ".zip") || !contains(name, "x86")) continue;
          if (!contains(name, "portable")) continue;
          consider(best, static_cast<int>(i), 3);
        } else {
          if (!ends_with(name, ".exe") || !contains(name, "portable")) continue;
          if (!contains(name, "x64")) continue;
          if (native != windows_native_shell) continue;
          consider(best, static_cast<int>(i), 3);
        }
        break;
      case install_form::unknown:
        break;
    }
  }
  return best.index;
}

bool digest_matches(const std::string& digest,
                    const std::string& actual_sha256) {
  std::string expected = lower_ascii(digest);
  // Trim whitespace the API might add.
  while (!expected.empty() && std::isspace(static_cast<unsigned char>(
                                 expected.front()))) {
    expected.erase(expected.begin());
  }
  while (!expected.empty() && std::isspace(static_cast<unsigned char>(
                                 expected.back()))) {
    expected.pop_back();
  }
  if (expected.rfind("sha256:", 0) == 0) expected = expected.substr(7);
  if (expected.size() != 64) return false;
  for (char c : expected) {
    if (!is_hex_digit(c)) return false;
  }
  return expected == lower_ascii(actual_sha256);
}

std::vector<std::string> installer_command(install_form form,
                                           const std::string& file) {
  switch (form) {
    case install_form::deb:
      return {"pkexec", "dpkg", "-i", file};
    case install_form::rpm:
      return {"pkexec", "rpm", "-U", "--replacepkgs", file};
    case install_form::windows_setup:
      // Inno Setup 6 silent switches. /NORESTART leaves the relaunch to us so
      // it happens after the installer process has actually exited.
      return {file, "/VERYSILENT", "/SUPPRESSMSGBOXES", "/NORESTART",
              "/NOCANCEL"};
    default:
      return {};
  }
}

bool is_privilege_cancel(int exit_code) {
  // pkexec: 126 = not authorized / dialog dismissed, 127 = not found.
  return exit_code == 126 || exit_code == 127;
}

namespace {

std::string batch_quote(const std::string& value) {
  std::string out = "\"";
  for (char c : value) {
    // A quote inside a cmd argument is escaped by doubling it.
    if (c == '"') out += "\"\"";
    else out.push_back(c);
  }
  out += "\"";
  return out;
}

std::string powershell_quote(const std::string& value) {
  std::string out = "'";
  for (char c : value) {
    if (c == '\'') out += "''";
    else out.push_back(c);
  }
  out += "'";
  return out;
}

}  // namespace

std::string portable_batch(long pid, const std::string& downloaded,
                           const std::string& target_dir,
                           const std::string& exe_name, long parent_pid) {
  std::ostringstream out;
  const std::string lower = lower_ascii(downloaded);
  const bool zip = ends_with(lower, ".zip");
  out << "@echo off\r\n"
      << "setlocal\r\n"
      << ":wait_pid\r\n"
      << "tasklist /FI \"PID eq " << pid
      << "\" 2>nul | find \"" << pid << "\" >nul\r\n"
      << "if not errorlevel 1 (\r\n"
      << "  timeout /t 1 /nobreak >nul\r\n"
      << "  goto wait_pid\r\n"
      << ")\r\n";
  if (parent_pid > 0) {
    // The shell owns moLink.exe in the extracted portable tree; extracting
    // over a running exe fails on Windows.
    out << "tasklist /FI \"PID eq " << parent_pid
        << "\" 2>nul | find \"" << parent_pid << "\" >nul\r\n"
        << "if not errorlevel 1 (\r\n"
        << "  timeout /t 1 /nobreak >nul\r\n"
        << "  goto wait_pid\r\n"
        << ")\r\n";
  }
  if (zip) {
    out << "powershell -NoProfile -ExecutionPolicy Bypass -Command "
        << "\"Expand-Archive -LiteralPath " << powershell_quote(downloaded)
        << " -DestinationPath " << powershell_quote(target_dir)
        << " -Force\"\r\n";
  } else {
    // The single-file portable is a self-extracting launcher: running it
    // extracts the new build to its own temp folder and starts it. The old
    // extracted tree must not be started again.
    out << "start \"\" " << batch_quote(downloaded) << "\r\n";
  }
  if (zip) {
    std::string exe_path = target_dir;
    if (!exe_path.empty() && exe_path.back() != '\\' &&
        exe_path.back() != '/') {
      exe_path += "\\";
    }
    exe_path += exe_name;
    out << "start \"\" " << batch_quote(exe_path) << "\r\n";
  }
  out << "del \"%~f0\"\r\n"
      << "exit /b\r\n";
  return out.str();
}

std::string shell_exe_name(bool windows, bool windows_native_shell) {
  if (!windows) return "moLink";
  return windows_native_shell ? "moLink-native.exe" : "moLink.exe";
}

std::string restart_target(install_form form, const std::string& core_path,
                           const std::string& appimage_path,
                           bool windows_native_shell) {
  if (form == install_form::appimage) return appimage_path;
  if (core_path.empty()) return std::string();
  const std::size_t slash = core_path.find_last_of("/\\");
  const std::string dir =
      slash == std::string::npos ? std::string() : core_path.substr(0, slash);
  if (dir.empty()) return std::string();
  const bool windows = form == install_form::windows_setup ||
                       form == install_form::windows_portable;
  return dir + "/" + shell_exe_name(windows, windows_native_shell);
}

}  // namespace update
}  // namespace molink
