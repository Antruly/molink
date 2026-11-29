#include "update_service.h"

#include <algorithm>
#include <cctype>
#include <cerrno>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <thread>
#include <type_traits>
#include <utility>

#include "sha256.h"
#include "version.h"

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#else
#include <fcntl.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>
extern char** environ;
#endif

#include <web/uvcpp_http_client.h>
#include <web/uvcpp_http_common.h>
#include <web/uvcpp_http_request.h>
#include <web/uvcpp_http_response.h>

#if UVCPP_OPENSSL_ENABLE
#include <ssl/uvcpp_ssl.h>
#include <ssl/uvcpp_ssl_context.h>
#endif

namespace molink {
namespace {

namespace fs = std::filesystem;

constexpr const char* kReleaseApi =
    "https://api.github.com/repos/Antruly/molink/releases/latest";
constexpr std::uint64_t kChunkBytes = 4ull * 1024 * 1024;
constexpr int kConnectTimeoutMs = 15000;
constexpr int kRequestTimeoutMs = 120000;

std::string g_release_api = kReleaseApi;

[[maybe_unused]] std::string lower_ascii(std::string value) {
  for (char& c : value) {
    c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
  }
  return value;
}

[[maybe_unused]] bool path_prefix(const std::string& path,
                                  const std::string& prefix) {
  if (prefix.empty() || path.size() < prefix.size()) return false;
  return lower_ascii(path.substr(0, prefix.size())) == lower_ascii(prefix);
}

std::string executable_path() {
#if defined(_WIN32)
  wchar_t buffer[32768] = {};
  const DWORD length =
      GetModuleFileNameW(nullptr, buffer,
                         static_cast<DWORD>(sizeof(buffer) / sizeof(buffer[0])));
  if (length == 0) return std::string();
  const int needed = WideCharToMultiByte(CP_UTF8, 0, buffer, -1, nullptr, 0,
                                         nullptr, nullptr);
  if (needed <= 1) return std::string();
  std::string out(static_cast<std::size_t>(needed - 1), '\0');
  WideCharToMultiByte(CP_UTF8, 0, buffer, -1, out.data(), needed, nullptr,
                      nullptr);
  return out;
#else
  std::error_code ec;
  const fs::path path = fs::read_symlink("/proc/self/exe", ec);
  if (ec) return std::string();
  return path.string();
#endif
}

std::string env_value(const char* name) {
  const char* value = std::getenv(name);
  return value == nullptr ? std::string() : std::string(value);
}

#if !defined(_WIN32)
bool command_matches(const std::string& command) {
  FILE* pipe = ::popen(command.c_str(), "r");
  if (pipe == nullptr) return false;
  char buffer[256];
  bool saw_output = false;
  while (std::fgets(buffer, sizeof(buffer), pipe) != nullptr) {
    saw_output = true;
  }
  const int status = ::pclose(pipe);
  return saw_output && status != -1 && WIFEXITED(status) &&
         WEXITSTATUS(status) == 0;
}
#endif

[[maybe_unused]] bool directory_writable(const fs::path& dir) {
  std::error_code ec;
  if (dir.empty() || !fs::is_directory(dir, ec)) return false;
  const fs::path probe =
      dir / (".molink-write-" + std::to_string(
                                   static_cast<long long>(
                                       std::chrono::steady_clock::now()
                                           .time_since_epoch()
                                           .count())));
  {
    std::ofstream out(probe, std::ios::binary | std::ios::trunc);
    if (!out) return false;
    out << "x";
  }
  fs::remove(probe, ec);
  return true;
}

#if defined(_WIN32)
std::wstring widen(const std::string& value) {
  if (value.empty()) return std::wstring();
  const int needed =
      MultiByteToWideChar(CP_UTF8, 0, value.c_str(),
                          static_cast<int>(value.size()), nullptr, 0);
  if (needed <= 0) return std::wstring();
  std::wstring out(static_cast<std::size_t>(needed), L'\0');
  MultiByteToWideChar(CP_UTF8, 0, value.c_str(),
                      static_cast<int>(value.size()), out.data(), needed);
  return out;
}

std::string parent_process_name(long pid) {
  if (pid <= 0) return std::string();
  HANDLE process = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE,
                               static_cast<DWORD>(pid));
  if (process == nullptr) return std::string();
  wchar_t buffer[32768] = {};
  DWORD length = static_cast<DWORD>(sizeof(buffer) / sizeof(buffer[0]));
  std::string out;
  if (QueryFullProcessImageNameW(process, 0, buffer, &length)) {
    const std::wstring full(buffer, length);
    const std::size_t slash = full.find_last_of(L"/\\");
    const std::wstring base =
        slash == std::wstring::npos ? full : full.substr(slash + 1);
    const int needed = WideCharToMultiByte(CP_UTF8, 0, base.c_str(), -1,
                                           nullptr, 0, nullptr, nullptr);
    if (needed > 1) {
      out.resize(static_cast<std::size_t>(needed - 1));
      WideCharToMultiByte(CP_UTF8, 0, base.c_str(), -1, out.data(), needed,
                          nullptr, nullptr);
    }
  }
  CloseHandle(process);
  return out;
}
#endif

struct parsed_url {
  bool tls = true;
  std::string host;
  int port = 443;
  std::string target = "/";
  std::string host_header;
};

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

struct http_result {
  int status = 0;
  std::string body;
  std::string content_range;
  std::string location;
  std::string error;
};

/// The system trust bundle, in the places OpenSSL-based builds usually find
/// it. libuvcpp's CLIENT context is supposed to load the system store, but the
/// release archive built against a minimal OpenSSL did not, which turned every
/// GitHub request into "unable to get local issuer certificate".
[[maybe_unused]] std::string ca_bundle_path() {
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

/// One blocking request, following redirects by hand.
///
/// libuvcpp's automatic following is same-origin only (deliberately, as an
/// SSRF guard), and GitHub release assets always redirect from github.com to
/// release-assets.githubusercontent.com. Each hop therefore gets its own
/// client: that is also what makes the Host header and TLS context correct for
/// the new origin.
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

bool http_get(const std::string& url,
              const std::vector<std::pair<std::string, std::string>>& headers,
              int timeout_ms, http_result& out) {
#if UVCPP_OPENSSL_ENABLE
  uvcpp::uvcpp_ssl_context tls_context(uvcpp::tls_mode::CLIENT);
  tls_context.set_verify_mode(uvcpp::tls_verify_mode::PEER_STRICT);
  const std::string ca_path = ca_bundle_path();
  if (!ca_path.empty()) tls_context.load_ca_file(ca_path);
#endif

  std::string current = url;
  for (int hop = 0; hop <= 5; ++hop) {
    parsed_url parsed;
    if (!parse_url(current, parsed, out.error)) return false;
    if (parsed.tls) {
#if !UVCPP_OPENSSL_ENABLE
      out.error = "this build has no TLS support";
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
    if (connected != 0) {
#if UVCPP_OPENSSL_ENABLE
      const std::string verify = peer_verify_or_empty(client);
      if (!verify.empty()) {
        out.error = "connect failed: " + verify;
      } else {
        out.error = "connect failed (code " + std::to_string(connected) + ")";
      }
#else
      out.error = "connect failed (code " + std::to_string(connected) + ")";
#endif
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
    if (rc != 0) {
      out.error = "request failed (code " + std::to_string(rc) + ")";
      return false;
    }
    const int status = static_cast<int>(response.status_code);
    if (status == 301 || status == 302 || status == 303 || status == 307 ||
        status == 308) {
      const std::string location =
          uvcpp::http_get_header(response.headers, "location", std::string());
      if (!location.empty()) {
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
  out.error = "too many redirects";
  return false;
}

std::string sha256_file(const fs::path& path, std::string& error) {
  std::ifstream in(path, std::ios::binary);
  if (!in) {
    error = "cannot reopen the downloaded file";
    return std::string();
  }
  sha256 hasher;
  std::vector<char> buffer(1024 * 1024);
  while (in) {
    in.read(buffer.data(), static_cast<std::streamsize>(buffer.size()));
    const std::streamsize got = in.gcount();
    if (got > 0) hasher.update(buffer.data(), static_cast<std::size_t>(got));
  }
  if (!in.eof()) {
    error = "reading the downloaded file failed";
    return std::string();
  }
  return hasher.hex_digest();
}

int run_command(const std::vector<std::string>& argv, std::string& error) {
#if defined(_WIN32)
  std::string quoted;
  for (const std::string& arg : argv) {
    if (!quoted.empty()) quoted += " ";
    quoted += "\"" + arg + "\"";
  }
  STARTUPINFOW startup{};
  startup.cb = sizeof(startup);
  PROCESS_INFORMATION process{};
  std::wstring command = widen(quoted);
  if (!CreateProcessW(nullptr, command.data(), nullptr, nullptr, FALSE, 0,
                      nullptr, nullptr, &startup, &process)) {
    error = "could not start the installer (error " +
            std::to_string(GetLastError()) + ")";
    return -1;
  }
  WaitForSingleObject(process.hProcess, INFINITE);
  DWORD code = 0;
  GetExitCodeProcess(process.hProcess, &code);
  CloseHandle(process.hThread);
  CloseHandle(process.hProcess);
  return static_cast<int>(code);
#else
  std::vector<char*> raw;
  raw.reserve(argv.size() + 1);
  for (const std::string& arg : argv) {
    raw.push_back(const_cast<char*>(arg.c_str()));
  }
  raw.push_back(nullptr);
  const pid_t pid = ::fork();
  if (pid < 0) {
    error = "could not fork the installer";
    return -1;
  }
  if (pid == 0) {
    ::execvp(raw[0], raw.data());
    ::_exit(127);
  }
  int status = 0;
  while (::waitpid(pid, &status, 0) < 0) {
    if (errno != EINTR) {
      error = "could not wait for the installer";
      return -1;
    }
  }
  if (!WIFEXITED(status)) {
    error = "the installer did not exit normally";
    return -1;
  }
  return WEXITSTATUS(status);
#endif
}

bool launch_detached(const std::string& executable,
                     const std::vector<std::string>& args,
                     std::string& error) {
#if defined(_WIN32)
  std::string command = "\"" + executable + "\"";
  for (const std::string& arg : args) command += " \"" + arg + "\"";
  STARTUPINFOW startup{};
  startup.cb = sizeof(startup);
  PROCESS_INFORMATION process{};
  std::wstring wide_command = widen(command);
  fs::path dir(executable);
  const std::wstring working = widen(dir.parent_path().string());
  if (!CreateProcessW(nullptr, wide_command.data(), nullptr, nullptr, FALSE,
                      DETACHED_PROCESS | CREATE_NEW_PROCESS_GROUP, nullptr,
                      working.empty() ? nullptr : working.c_str(), &startup,
                      &process)) {
    error = "could not launch " + executable + " (error " +
            std::to_string(GetLastError()) + ")";
    return false;
  }
  CloseHandle(process.hThread);
  CloseHandle(process.hProcess);
  return true;
#else
  const pid_t pid = ::fork();
  if (pid < 0) {
    error = "could not fork the new process";
    return false;
  }
  if (pid == 0) {
    ::setsid();
    std::vector<char*> raw;
    raw.reserve(args.size() + 2);
    raw.push_back(const_cast<char*>(executable.c_str()));
    for (const std::string& arg : args) {
      raw.push_back(const_cast<char*>(arg.c_str()));
    }
    raw.push_back(nullptr);
    ::execv(executable.c_str(), raw.data());
    ::_exit(127);
  }
  return true;
#endif
}

/// Replaces this process with the AppImage. Only returns on failure.
bool exec_appimage(const std::string& path) {
#if defined(_WIN32)
  (void)path;
  return false;
#else
  char* argv[] = {const_cast<char*>(path.c_str()), nullptr};
  ::execv(path.c_str(), argv);
  return false;
#endif
}

std::string phase_to_form(update::install_form form) {
  switch (form) {
    case update::install_form::appimage:
      return "appimage";
    case update::install_form::deb:
      return "deb";
    case update::install_form::rpm:
      return "rpm";
    case update::install_form::windows_setup:
      return "windows_setup";
    case update::install_form::windows_portable:
      return "windows_portable";
    case update::install_form::android_apk:
      return "android_apk";
    case update::install_form::macos_dmg:
      return "macos_dmg";
    case update::install_form::unknown:
      break;
  }
  return "unknown";
}

fs::path unique_temp_directory() {
  std::error_code ec;
  const fs::path base = fs::temp_directory_path(ec);
  const auto stamp =
      std::chrono::duration_cast<std::chrono::milliseconds>(
          std::chrono::system_clock::now().time_since_epoch())
          .count();
  fs::path dir = base / ("molink-update-" + std::to_string(stamp));
  fs::create_directories(dir, ec);
  return dir;
}

}  // namespace

std::string update_service::release_api_url() {
  // A mirror or a local test server can be pointed at without rebuilding.
  const std::string override_url = env_value("MOLINK_UPDATE_API");
  return override_url.empty() ? g_release_api : override_url;
}

void update_service::set_release_api_url_for_tests(const std::string& url) {
  g_release_api = url.empty() ? kReleaseApi : url;
}

update::runtime_environment update_service::detect_environment(
    long parent_pid, std::string* core_path) {
  update::runtime_environment env;
  const std::string core = executable_path();
  if (core_path != nullptr) *core_path = core;

#if defined(_WIN32)
  env.platform = update::platform_kind::windows_os;
#if defined(_M_ARM64)
  env.arch = "arm64";
#elif defined(_M_IX86)
  env.arch = "x86";
#else
  env.arch = "x64";
#endif
  const std::string variant = lower_ascii(env_value("MOLINK_SHELL_VARIANT"));
  const std::string parent = lower_ascii(parent_process_name(parent_pid));
  env.windows_native_shell =
      variant == "native" || parent.find("native") != std::string::npos;
  const fs::path dir = fs::path(core).parent_path();
  std::error_code ec;
  const bool marker = fs::exists(dir / "portable", ec);
  std::string program_files = env_value("ProgramFiles");
  const std::string program_files_x86 = env_value("ProgramFiles(x86)");
  const std::string dir_text = dir.string();
  const bool under_program_files =
      path_prefix(dir_text, program_files) ||
      path_prefix(dir_text, program_files_x86);
  env.windows_portable =
      marker || (!under_program_files && directory_writable(dir));
#elif defined(__APPLE__)
  env.platform = update::platform_kind::macos_os;
  (void)parent_pid;
#if defined(__aarch64__) || defined(__arm64__)
  env.arch = "arm64";
#else
  env.arch = "x64";
#endif
  env.macos = true;
#elif defined(__ANDROID__)
  env.platform = update::platform_kind::android_os;
  env.android = true;
  env.arch = "arm64";
#else
  env.platform = update::platform_kind::linux_os;
  (void)parent_pid;
#if defined(__x86_64__)
  env.arch = "x64";
#elif defined(__i386__)
  env.arch = "x86";
#elif defined(__aarch64__)
  env.arch = "arm64";
#endif
  env.appimage = !env_value("APPIMAGE").empty();
  if (!core.empty()) {
    // dpkg -S / rpm -qf are the authoritative checks: an unpacked dev build
    // under /tmp is neither, even on Debian. The distro marker is only a
    // fallback for a core started from a path the package database does not
    // know (for example a copied binary).
    const bool opt_layout = core.rfind("/opt/molink/", 0) == 0;
    const bool usr_layout = core.rfind("/usr/", 0) == 0;
    if (opt_layout || usr_layout) {
      env.deb = command_matches("dpkg -S '" + core + "' 2>/dev/null");
      if (!env.deb) env.rpm = command_matches("rpm -qf '" + core + "' 2>/dev/null");
      if (!env.deb && !env.rpm) {
        std::error_code ec;
        if (fs::exists("/etc/debian_version", ec)) {
          env.deb = true;
        } else if (fs::exists("/etc/redhat-release", ec) ||
                   fs::exists("/etc/fedora-release", ec)) {
          env.rpm = true;
        }
      }
    }
  }
#endif
  return env;
}

update_service::update_service(update_settings settings)
    : settings_(std::move(settings)),
      temp_directory_(unique_temp_directory().string()) {
  state_.current = settings_.current_version;
  state_.form = phase_to_form(update::detect_form(settings_.env));
}

update_snapshot update_service::snapshot() const {
  std::lock_guard<std::mutex> lock(mutex_);
  return state_;
}

int update_service::asset_index_by_name(const std::string& name) const {
  std::lock_guard<std::mutex> lock(mutex_);
  for (std::size_t i = 0; i < assets_.size(); ++i) {
    if (assets_[i].name == name) return static_cast<int>(i);
  }
  return -1;
}

std::vector<update::asset> update_service::available_assets() const {
  std::lock_guard<std::mutex> lock(mutex_);
  return assets_;
}

int update_service::subscribe(listener callback) {
  if (!callback) return 0;
  std::lock_guard<std::mutex> lock(mutex_);
  const int id = next_listener_++;
  listeners_[id] = std::move(callback);
  return id;
}

void update_service::unsubscribe(int id) {
  std::lock_guard<std::mutex> lock(mutex_);
  listeners_.erase(id);
}

void update_service::publish(const update_snapshot& state) {
  std::vector<listener> callbacks;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    for (const auto& entry : listeners_) callbacks.push_back(entry.second);
  }
  for (const listener& callback : callbacks) {
    try {
      callback(state);
    } catch (...) {
      // A broken relay must not take the updater down.
    }
  }
}

void update_service::set_phase(update_phase phase,
                               const std::string& error_code,
                               const std::string& message) {
  update_snapshot snapshot_copy;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    state_.phase = phase;
    state_.error_code = error_code;
    state_.message = message;
    if (phase != update_phase::error &&
        phase != update_phase::needs_privilege) {
      state_.exit_code = 0;
    }
    snapshot_copy = state_;
  }
  publish(snapshot_copy);
}

void update_service::set_progress(std::uint64_t bytes, std::uint64_t total) {
  update_snapshot snapshot_copy;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    state_.bytes = bytes;
    state_.total_bytes = total;
    state_.progress =
        total == 0 ? 0.0
                   : (std::min)(1.0, static_cast<double>(bytes) /
                                       static_cast<double>(total));
    snapshot_copy = state_;
  }
  publish(snapshot_copy);
}

void update_service::start_check() {
  bool expected = false;
  if (!busy_.compare_exchange_strong(expected, true)) return;
  // Set the phase before returning to the caller: the API snapshots the state
  // immediately after start_check(), and an old "idle" would make the page
  // think the check had already finished.
  set_phase(update_phase::checking);
  std::thread([this] {
    check_locked();
    busy_.store(false);
  }).detach();
}

void update_service::start_apply(int asset_index, bool restart) {
  bool expected = false;
  if (!busy_.compare_exchange_strong(expected, true)) {
    set_phase(update_phase::error, "busy",
              "another update operation is in progress");
    return;
  }
  bool has_asset = false;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    has_asset = asset_index >= 0 ||
                (state_.asset_index >= 0 && !state_.asset.url.empty());
  }
  // Same reason as start_check(): the caller's response must already be a
  // phase the page knows to poll.
  set_phase(has_asset ? update_phase::downloading : update_phase::checking);
  std::thread([this, asset_index, restart] {
    apply_locked(asset_index, restart);
    busy_.store(false);
  }).detach();
}

update_result update_service::check_blocking() {
  bool expected = false;
  if (!busy_.compare_exchange_strong(expected, true)) {
    return update_result::busy;
  }
  const update_result result = check_locked();
  busy_.store(false);
  return result;
}

update_result update_service::apply_blocking(int asset_index, bool restart) {
  bool expected = false;
  if (!busy_.compare_exchange_strong(expected, true)) {
    return update_result::busy;
  }
  const update_result result = apply_locked(asset_index, restart);
  busy_.store(false);
  return result;
}

update_result update_service::check_locked(bool settle) {
  set_phase(update_phase::checking);
  {
    std::lock_guard<std::mutex> lock(mutex_);
    state_.current = settings_.current_version;
  }
  http_result response;
  if (!http_get(release_api_url(), {}, kRequestTimeoutMs, response)) {
    set_phase(update_phase::error, "network",
              response.error.empty() ? "network request failed"
                                     : response.error);
    return update_result::network;
  }
  if (response.status != 200) {
    set_phase(update_phase::error, "network",
              "GitHub API returned HTTP " + std::to_string(response.status));
    return update_result::network;
  }
  std::string tag;
  std::vector<update::asset> assets;
  std::string parse_error;
  if (!update::parse_release_json(response.body, tag, assets, parse_error)) {
    set_phase(update_phase::error, "parse", parse_error);
    return update_result::network;
  }
  const std::string latest = update::normalize_version(tag);
  const bool available = update::is_newer(latest, settings_.current_version);
  int index = -1;
  if (available) {
    const update::install_form form = update::detect_form(settings_.env);
    index = update::select_asset(assets, form, settings_.env.arch,
                                 settings_.env.windows_native_shell);
    if (index < 0 && settings_.require_form_asset) {
      {
        std::lock_guard<std::mutex> lock(mutex_);
        state_.latest = latest;
        state_.update_available = true;
        state_.asset_index = -1;
        state_.asset = update::asset{};
      }
      set_phase(update_phase::error, "no_asset",
                "the latest release has no artifact for this installation (" +
                    phase_to_form(form) + ")");
      return update_result::failed;
    }
  }
  {
    std::lock_guard<std::mutex> lock(mutex_);
    assets_ = assets;
    state_.current = settings_.current_version;
    state_.latest = latest;
    state_.update_available = available;
    state_.asset_index = index;
    state_.asset = index >= 0 ? assets[static_cast<std::size_t>(index)]
                              : update::asset{};
    state_.bytes = 0;
    state_.total_bytes = index >= 0 ? state_.asset.size : 0;
    state_.progress = 0.0;
    state_.error_code.clear();
    state_.message.clear();
    state_.exit_code = 0;
  }
  // When this check is the first half of apply(), leaving the phase at
  // "checking" keeps the page's poll loop alive across the check -> download
  // hand-off instead of stopping on a momentary "idle". A check that found
  // nothing has no next phase, so it always settles.
  if (settle || !available) set_phase(update_phase::idle);
  return available ? update_result::ok : update_result::up_to_date;
}

bool update_service::download(const update::asset& asset,
                              const std::string& destination,
                              std::string& error_code, std::string& error) {
  fs::path destination_path(destination);
  {
    std::ofstream out(destination_path, std::ios::binary | std::ios::trunc);
    if (!out) {
      error_code = "download";
      error = "cannot create the download file";
      return false;
    }
  }
  const std::uint64_t total = asset.size;
  std::uint64_t offset = 0;
  while (total == 0 || offset < total) {
    std::vector<std::pair<std::string, std::string>> headers;
    if (total > 0) {
      const std::uint64_t end =
          (std::min)(total, offset + kChunkBytes) - 1;
      headers.push_back({"Range", "bytes=" + std::to_string(offset) + "-" +
                                      std::to_string(end)});
    }
    http_result response;
    if (!http_get(asset.url, headers, kRequestTimeoutMs, response)) {
      error_code = "network";
      error = response.error.empty() ? "download request failed"
                                     : response.error;
      return false;
    }
    if (response.status == 416 && total > 0 && offset >= total) break;
    if (response.status != 200 && response.status != 206) {
      error_code = "download";
      error = "download returned HTTP " + std::to_string(response.status);
      return false;
    }
    if (response.body.empty()) {
      error_code = "download";
      error = "download returned no data";
      return false;
    }
    if (response.status == 206 && !response.content_range.empty()) {
      // "bytes 0-4194303/12345678": the CDN must answer the range we asked
      // for, otherwise appending would duplicate bytes.
      const std::size_t space = response.content_range.find(' ');
      const std::size_t dash = response.content_range.find('-', space);
      const std::uint64_t start =
          space == std::string::npos || dash == std::string::npos
              ? offset
              : std::strtoull(
                    response.content_range.c_str() + space + 1, nullptr, 10);
      if (start != offset) {
        error_code = "download";
        error = "the server returned an unexpected byte range";
        return false;
      }
    }
    {
      std::ofstream out(destination_path,
                        std::ios::binary | std::ios::app);
      if (!out) {
        error_code = "download";
        error = "cannot write the download file";
        return false;
      }
      out.write(response.body.data(),
                static_cast<std::streamsize>(response.body.size()));
      if (!out) {
        error_code = "download";
        error = "writing the download file failed";
        return false;
      }
    }
    offset += response.body.size();
    set_progress(total == 0 ? offset : (std::min)(offset, total), total);
    if (response.status == 200) {
      // The server ignored Range; the body is the whole file.
      break;
    }
  }
  if (total > 0) {
    std::error_code ec;
    const std::uint64_t actual = fs::file_size(destination_path, ec);
    if (ec || actual != total) {
      error_code = "download";
      error = "downloaded size does not match the release (" +
              std::to_string(ec ? 0 : actual) + " of " +
              std::to_string(total) + " bytes)";
      fs::remove(destination_path, ec);
      return false;
    }
  }
  set_progress(offset, total == 0 ? offset : total);
  return true;
}

update_result update_service::install(const update::asset& asset,
                                      const std::string& downloaded,
                                      bool restart) {
  (void)asset;
  const update::install_form form = update::detect_form(settings_.env);
  set_phase(update_phase::installing);
  if (form == update::install_form::appimage) {
    const fs::path target(settings_.appimage_path);
    if (target.empty()) {
      set_phase(update_phase::error, "unsupported",
                "APPIMAGE is not set, cannot replace this build");
      return update_result::unsupported;
    }
    const fs::path staged = target.string() + ".new";
    std::error_code ec;
    fs::copy_file(downloaded, staged, fs::copy_options::overwrite_existing,
                  ec);
    if (ec) {
      set_phase(update_phase::error, "install",
                "cannot write " + staged.string() + ": " + ec.message());
      return update_result::failed;
    }
#if !defined(_WIN32)
    if (::chmod(staged.c_str(), 0755) != 0) {
      fs::remove(staged, ec);
      set_phase(update_phase::error, "install",
                "cannot make the new AppImage executable");
      return update_result::failed;
    }
#endif
    fs::rename(staged, target, ec);
    if (ec) {
      fs::remove(staged, ec);
      set_phase(update_phase::error, "install",
                "cannot replace the AppImage: " + ec.message());
      return update_result::failed;
    }
    if (!restart) {
      set_phase(update_phase::needs_restart, {},
                "the new AppImage is in place; restart moLink to use it");
      return update_result::ok;
    }
    // execv replaces this process with the newly installed image; only
    // returns when that failed.
    if (exec_appimage(settings_.appimage_path)) {
      set_phase(update_phase::done);
      return update_result::ok;
    }
    std::string error;
    if (launch_detached(settings_.appimage_path, {}, error)) {
      if (settings_.request_exit) settings_.request_exit();
      set_phase(update_phase::done);
      return update_result::ok;
    }
    set_phase(update_phase::error, "install", error);
    return update_result::failed;
  }

  if (form == update::install_form::windows_portable) {
    const fs::path core(settings_.core_path);
    std::string target_dir = core.parent_path().string();
    if (target_dir.empty()) {
      set_phase(update_phase::error, "install",
                "cannot determine the portable folder");
      return update_result::failed;
    }
    const std::string batch = update::portable_batch(
#if defined(_WIN32)
        static_cast<long>(GetCurrentProcessId()),
#else
        static_cast<long>(::getpid()),
#endif
        downloaded, target_dir,
        update::shell_exe_name(true, settings_.env.windows_native_shell),
        settings_.parent_pid);
    const fs::path batch_path = fs::path(temp_directory_) / "apply-update.bat";
    {
      std::ofstream out(batch_path, std::ios::binary | std::ios::trunc);
      if (!out) {
        set_phase(update_phase::error, "install",
                  "cannot write the update helper");
        return update_result::failed;
      }
      out << "@chcp 65001 >nul\r\n" << batch;
    }
    std::string error;
#if defined(_WIN32)
    std::wstring command =
        L"cmd.exe /c \"" + widen(batch_path.string()) + L"\"";
    STARTUPINFOW startup{};
    startup.cb = sizeof(startup);
    PROCESS_INFORMATION process{};
    const BOOL started = CreateProcessW(
        nullptr, command.data(), nullptr, nullptr, FALSE,
        DETACHED_PROCESS | CREATE_NEW_PROCESS_GROUP, nullptr, nullptr,
        &startup, &process);
    if (started) {
      CloseHandle(process.hThread);
      CloseHandle(process.hProcess);
    } else {
      error = "could not start the update helper (error " +
              std::to_string(GetLastError()) + ")";
    }
    if (!started) {
#else
    if (!launch_detached("/bin/sh",
                         {"-c", "exec cmd.exe /c '" + batch_path.string() +
                                     "'"}, error)) {
#endif
      set_phase(update_phase::error, "install", error);
      return update_result::failed;
    }
    if (!restart) {
      set_phase(update_phase::needs_restart, {},
                "the portable update helper is waiting for moLink to close");
      return update_result::ok;
    }
    if (settings_.request_exit) settings_.request_exit();
    set_phase(update_phase::needs_restart, {},
              "restarting into the updated portable build");
    return update_result::ok;
  }

  if (form == update::install_form::windows_setup) {
    const std::vector<std::string> command =
        update::installer_command(form, downloaded);
    std::string error;
    const int exit_code = run_command(command, error);
    if (exit_code != 0) {
      {
        std::lock_guard<std::mutex> lock(mutex_);
        state_.exit_code = exit_code;
      }
      if (exit_code < 0) {
        set_phase(update_phase::error, "install",
                  error.empty() ? "the installer could not start" : error);
        return update_result::failed;
      }
      set_phase(update_phase::error, "install",
                "the installer exited with code " +
                    std::to_string(exit_code));
      return update_result::failed;
    }
  } else if (form == update::install_form::deb ||
             form == update::install_form::rpm) {
    const std::vector<std::string> command =
        update::installer_command(form, downloaded);
    std::string error;
    const int exit_code = run_command(command, error);
    {
      std::lock_guard<std::mutex> lock(mutex_);
      state_.exit_code = exit_code;
    }
    if (exit_code != 0) {
      if (update::is_privilege_cancel(exit_code)) {
        set_phase(update_phase::needs_privilege, "privilege",
                  "authorization was cancelled");
        return update_result::privilege;
      }
      set_phase(update_phase::error, "install",
                error.empty()
                    ? "the package manager exited with code " +
                          std::to_string(exit_code)
                    : error);
      return update_result::failed;
    }
  } else {
    set_phase(update_phase::error, "unsupported",
              "this installation type cannot be updated automatically");
    return update_result::unsupported;
  }

  if (!restart) {
    set_phase(update_phase::needs_restart, {},
              "the update is installed; restart moLink to use it");
    return update_result::ok;
  }
  const std::string target =
      update::restart_target(form, settings_.core_path,
                             settings_.appimage_path,
                             settings_.env.windows_native_shell);
  if (!target.empty()) {
    std::string error;
    if (!launch_detached(target, {}, error)) {
      set_phase(update_phase::needs_restart, {},
                "installed, but the restart failed: " + error);
      return update_result::ok;
    }
  }
  if (settings_.request_exit) settings_.request_exit();
  set_phase(update_phase::done);
  return update_result::ok;
}

update_result update_service::apply_locked(int asset_index, bool restart) {
  update::asset selected;
  int selected_index = asset_index;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    if (selected_index < 0) selected_index = state_.asset_index;
    if (selected_index >= 0 &&
        selected_index < static_cast<int>(assets_.size())) {
      selected = assets_[static_cast<std::size_t>(selected_index)];
    } else if (selected_index >= 0) {
      selected = state_.asset;
    }
    state_.exit_code = 0;
  }
  if (selected_index < 0 || selected.url.empty()) {
    const update_result checked = check_locked(/*settle=*/false);
    if (checked == update_result::up_to_date) return checked;
    if (checked != update_result::ok) return checked;
    bool missing = false;
    {
      std::lock_guard<std::mutex> lock(mutex_);
      selected_index = state_.asset_index;
      selected = state_.asset;
      missing = selected_index < 0 || selected.url.empty();
    }
    if (missing) {
      set_phase(update_phase::error, "no_asset",
                "no downloadable artifact was selected");
      return update_result::failed;
    }
  }
  {
    std::lock_guard<std::mutex> lock(mutex_);
    state_.update_available = true;
    state_.asset_index = selected_index;
    state_.asset = selected;
    state_.bytes = 0;
    state_.total_bytes = selected.size;
    state_.progress = 0.0;
  }
  set_phase(update_phase::downloading);
  set_progress(0, selected.size);
  const fs::path destination =
      fs::path(temp_directory_) / std::to_string(selected_index) / "asset.bin";
  std::error_code ec;
  fs::create_directories(destination.parent_path(), ec);
  std::string error_code;
  std::string error;
  if (!download(selected, destination.string(), error_code, error)) {
    set_phase(update_phase::error, error_code, error);
    return error_code == "network" ? update_result::network
                                   : update_result::failed;
  }
  downloaded_path_ = destination.string();

  set_phase(update_phase::verifying);
  if (!selected.digest.empty()) {
    std::string hash_error;
    const std::string actual = sha256_file(destination, hash_error);
    if (actual.empty() || !update::digest_matches(selected.digest, actual)) {
      fs::remove(destination, ec);
      set_phase(update_phase::error, "checksum",
                hash_error.empty()
                    ? "the downloaded file does not match the published digest"
                    : hash_error);
      return update_result::checksum;
    }
  }
  return install(selected, destination.string(), restart);
}

}  // namespace molink
