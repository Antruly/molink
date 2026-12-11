// Windows implementation of the core supervisor backend.
//
// The helper is launched by molink-service.exe as SYSTEM in the console
// session. It may find a core already running (the desktop shell starts one
// and then asks the service to start), in which case it waits for that core
// instead of launching a second one that would fight over port 28418. Once the
// core is gone it owns the child: launch, wait, log the exit code, and restart
// with backoff according to supervisor_policy.cpp.

#ifndef UNICODE
#define UNICODE
#endif
#ifndef _UNICODE
#define _UNICODE
#endif
#define WIN32_LEAN_AND_MEAN
#ifndef _WIN32_WINNT
#define _WIN32_WINNT 0x0601
#endif

#include "core_supervisor.h"

// winsock2.h must precede windows.h; WIN32_LEAN_AND_MEAN keeps the latter
// from pulling in the old winsock.h that would conflict.
#include <winsock2.h>
#include <windows.h>
#include <tlhelp32.h>
#include <iphlpapi.h>
#include <userenv.h>
#include <wtsapi32.h>

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <mutex>
#include <string>
#include <vector>

#include "diag_log.h"
#include "platform/paths.h"
#include "service_paths.h"

namespace molink {
namespace supervisor {
namespace {

namespace fs = std::filesystem;

/// Paths and Global\ object names for the service that launched this helper.
/// Configured by make_core_supervisor() before the backend is constructed; the
/// helper runs one supervisor per process.
molink::service_paths::paths g_paths;

constexpr wchar_t kCoreExeName[] = L"molink-core.exe";

void append_line(const std::wstring& path, const std::string& line) {
  if (path.empty()) return;
  std::ofstream out(fs::path(path), std::ios::app | std::ios::binary);
  if (out) out << line << "\n";
}

void write_helper_log(const std::string& line) {
  append_line(g_paths.helper_log, line);
}

void write_service_log(const std::string& line) {
  append_line(g_paths.service_log, line);
}

std::string utf8_text(const std::wstring& value) {
  if (value.empty()) return std::string();
  const int size = WideCharToMultiByte(CP_UTF8, 0, value.data(),
                                       static_cast<int>(value.size()),
                                       nullptr, 0, nullptr, nullptr);
  if (size <= 0) return std::string();
  std::string out(static_cast<std::size_t>(size), '\0');
  WideCharToMultiByte(CP_UTF8, 0, value.data(),
                      static_cast<int>(value.size()), out.data(), size,
                      nullptr, nullptr);
  return out;
}

bool enable_privilege(const wchar_t* name) {
  HANDLE token = nullptr;
  if (!OpenProcessToken(GetCurrentProcess(),
                        TOKEN_ADJUST_PRIVILEGES | TOKEN_QUERY, &token)) {
    return false;
  }
  LUID luid{};
  bool ok = false;
  if (LookupPrivilegeValueW(nullptr, name, &luid)) {
    TOKEN_PRIVILEGES privileges{};
    privileges.PrivilegeCount = 1;
    privileges.Privileges[0].Luid = luid;
    privileges.Privileges[0].Attributes = SE_PRIVILEGE_ENABLED;
    ok = AdjustTokenPrivileges(token, FALSE, &privileges,
                               sizeof(privileges), nullptr, nullptr) != 0 &&
         GetLastError() == ERROR_SUCCESS;
  }
  CloseHandle(token);
  return ok;
}

bool file_exists(const std::wstring& path) {
  if (path.empty()) return false;
  const DWORD attributes = GetFileAttributesW(path.c_str());
  return attributes != INVALID_FILE_ATTRIBUTES &&
         (attributes & FILE_ATTRIBUTE_DIRECTORY) == 0;
}

std::wstring trim(std::wstring value) {
  const auto is_space = [](wchar_t c) {
    return c == L' ' || c == L'\t' || c == L'\r' || c == L'\n' || c == L'"';
  };
  while (!value.empty() && is_space(value.front())) value.erase(value.begin());
  while (!value.empty() && is_space(value.back())) value.pop_back();
  // A UTF-8 BOM is not meaningful in a path file, but strip one anyway.
  if (value.size() >= 3 && value[0] == 0xFEFF) value.erase(value.begin());
  return value;
}

std::wstring read_first_line(const std::wstring& path) {
  std::ifstream in(fs::path(path), std::ios::binary);
  if (!in) return std::wstring();
  std::string bytes;
  std::getline(in, bytes);
  if (bytes.empty()) return std::wstring();
  const int needed = MultiByteToWideChar(CP_UTF8, 0, bytes.data(),
                                         static_cast<int>(bytes.size()),
                                         nullptr, 0);
  if (needed <= 0) return std::wstring();
  std::wstring out(static_cast<std::size_t>(needed), L'\0');
  MultiByteToWideChar(CP_UTF8, 0, bytes.data(),
                      static_cast<int>(bytes.size()), out.data(), needed);
  return trim(out);
}

std::wstring env_var(const wchar_t* name) {
  wchar_t buffer[32768] = {};
  const DWORD length =
      GetEnvironmentVariableW(name, buffer, static_cast<DWORD>(std::size(buffer)));
  if (length == 0 || length >= std::size(buffer)) return std::wstring();
  return std::wstring(buffer, length);
}

std::wstring exe_dir() {
  wchar_t buffer[32768] = {};
  const DWORD length =
      GetModuleFileNameW(nullptr, buffer, static_cast<DWORD>(std::size(buffer)));
  if (length == 0 || length >= std::size(buffer)) return std::wstring();
  fs::path path(std::wstring(buffer, length));
  return path.parent_path().wstring();
}

std::wstring join_path(const std::wstring& dir, const wchar_t* name) {
  if (dir.empty()) return std::wstring();
  fs::path path(dir);
  path /= name;
  return path.wstring();
}

std::wstring parent_dir(const std::wstring& path) {
  if (path.empty()) return std::wstring();
  return fs::path(path).parent_path().wstring();
}

/// Directories this service considers its own. The core normally sits next to
/// the packaged service (`core.path`, written by the installer), while the
/// running helper is copied to the service data directory; the environment
/// override is honoured because start_core honours it too.
///
/// The full product keeps its historical fallbacks (parent directories and
/// Program Files\moLink) so an upgrade still finds an old layout. The
/// host-only product must not: falling back to Program Files\moLink would make
/// it launch the full product's core when its own core is missing.
std::vector<std::wstring> core_directories() {
  std::vector<std::wstring> dirs;
  auto add = [&dirs](std::wstring dir) {
    while (dir.size() > 1 && (dir.back() == L'\\' || dir.back() == L'/')) {
      dir.pop_back();
    }
    if (dir.empty()) return;
    for (const std::wstring& existing : dirs) {
      if (_wcsicmp(existing.c_str(), dir.c_str()) == 0) return;
    }
    dirs.push_back(std::move(dir));
  };

  const std::wstring hint = read_first_line(g_paths.core_path_hint);
  if (!hint.empty()) add(parent_dir(hint));
  const std::wstring env = trim(env_var(L"MOLINK_CORE"));
  if (!env.empty()) add(parent_dir(env));

  const std::wstring dir = exe_dir();
  if (!dir.empty()) {
    add(dir);
    if (molink::service_paths::is_legacy_service(g_paths.service_name)) {
      const std::wstring parent = parent_dir(dir);
      add(parent);
      add(parent_dir(parent));
      for (const wchar_t* base :
           {L"ProgramFiles", L"ProgramW6432", L"ProgramFiles(x86)"}) {
        const std::wstring root = env_var(base);
        if (!root.empty()) add(join_path(root, L"moLink"));
      }
    }
  }
  return dirs;
}

bool path_is_own_core(const std::wstring& path,
                      const std::vector<std::wstring>& own_dirs) {
  if (path.empty()) return false;
  for (const std::wstring& dir : own_dirs) {
    if (molink::service_paths::is_core_path_in_dir(path, dir)) return true;
  }
  return false;
}

/// Install-directory leaf of the other moLink product (`moLinkHost` when this
/// is the full product, `moLink` when this is host-only). Both products can be
/// installed side by side; a core under the other leaf is never ours to adopt.
///
/// The leaf comes from the service name, not from
/// `platform::host_only_product()`: the service and helper binaries are one
/// shared build installed into both trees, so the compile-time flag is false
/// inside the host-only helper too and the other product's core then logged
/// `own=0 other=0` in the field.
std::string other_product_leaf() {
  return utf8_text(molink::service_paths::other_product_leaf(g_paths.service_name));
}

bool path_is_under_other_product(const std::wstring& path) {
  if (path.empty()) return false;
  return molink::platform::path_is_under_product_dir(
      utf8_text(path), other_product_leaf(),
      molink::platform::os_family::windows);
}

/// Where molink-core.exe lives. `core.path` is written by the service
/// installer so a package that keeps the core outside the service directory
/// still works; the environment and (for the full product) conventional
/// install locations follow.
std::wstring resolve_core_path() {
  // The hint and the environment variable name an executable directly (the
  // installer writes ...\molink-core.exe), so honour them verbatim before
  // looking for the conventional name in each directory.
  const std::wstring hint = read_first_line(g_paths.core_path_hint);
  if (!hint.empty() && file_exists(hint)) return hint;
  const std::wstring env = trim(env_var(L"MOLINK_CORE"));
  if (!env.empty() && file_exists(env)) return env;
  for (const std::wstring& dir : core_directories()) {
    const std::wstring candidate = join_path(dir, kCoreExeName);
    if (file_exists(candidate)) return candidate;
  }
  return std::wstring();
}

/// The full path of a running process, or empty when the caller may not query
/// it. Callers must not guess ownership from an empty path.
std::wstring process_image_path(DWORD pid) {
  if (pid == 0) return std::wstring();
  HANDLE process =
      OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
  if (process == nullptr) return std::wstring();
  wchar_t buffer[32768] = {};
  DWORD size = static_cast<DWORD>(std::size(buffer));
  const BOOL ok = QueryFullProcessImageNameW(process, 0, buffer, &size);
  CloseHandle(process);
  if (!ok || size == 0) return std::wstring();
  return std::wstring(buffer, size);
}

/// Whether the helper can bind `port` on all interfaces. The core binds
/// 0.0.0.0, so a loopback-only probe would give a false positive.
bool tcp_port_available(int port) {
  static std::once_flag winsock_once;
  static bool winsock_ready = false;
  std::call_once(winsock_once, [] {
    WSADATA data{};
    winsock_ready = WSAStartup(MAKEWORD(2, 2), &data) == 0;
  });
  if (!winsock_ready) return false;

  SOCKET probe = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
  if (probe == INVALID_SOCKET) return false;
  sockaddr_in address{};
  address.sin_family = AF_INET;
  address.sin_addr.s_addr = htonl(INADDR_ANY);
  address.sin_port = htons(static_cast<unsigned short>(port));
  const int result =
      bind(probe, reinterpret_cast<sockaddr*>(&address), sizeof(address));
  const int error = result == 0 ? 0 : WSAGetLastError();
  closesocket(probe);
  if (result != 0) {
    write_helper_log("core.port busy port=" + std::to_string(port) +
                     " error=" + std::to_string(error));
    return false;
  }
  return true;
}

/// Ask the core on loopback whether it is still serving. A wedged core keeps
/// the listening socket bound and the kernel still completes the TCP
/// handshake from the accept backlog, so a successful connect proves nothing:
/// only a real HTTP status line does. The caller runs this on the supervision
/// thread, so both phases are bounded by `timeout_ms`.
bool core_answers_http(int port, int timeout_ms) {
  if (port <= 0 || port > 65535) return false;
  static std::once_flag winsock_once;
  static bool winsock_ready = false;
  std::call_once(winsock_once, [] {
    WSADATA data{};
    winsock_ready = WSAStartup(MAKEWORD(2, 2), &data) == 0;
  });
  if (!winsock_ready) return false;

  SOCKET sock = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
  if (sock == INVALID_SOCKET) return false;

  sockaddr_in address{};
  address.sin_family = AF_INET;
  address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  address.sin_port = htons(static_cast<unsigned short>(port));

  u_long nonblocking = 1;
  ioctlsocket(sock, FIONBIO, &nonblocking);

  bool answered = false;
  if (connect(sock, reinterpret_cast<sockaddr*>(&address), sizeof(address)) ==
          0 ||
      WSAGetLastError() == WSAEWOULDBLOCK) {
    // `/api/device` is the endpoint the desktop shell uses to adopt a core, so
    // a core that answers it is a core the UI can use.
    const std::string request =
        "GET /api/device HTTP/1.0\r\nHost: 127.0.0.1\r\n"
        "Connection: close\r\n\r\n";
    std::size_t sent = 0;
    std::string response;
    char buffer[64];
    const ULONGLONG deadline =
        GetTickCount64() + static_cast<ULONGLONG>(timeout_ms);
    while (GetTickCount64() < deadline) {
      fd_set reads;
      fd_set writes;
      fd_set errors;
      FD_ZERO(&reads);
      FD_ZERO(&writes);
      FD_ZERO(&errors);
      FD_SET(sock, &reads);
      FD_SET(sock, &errors);
      if (sent < request.size()) FD_SET(sock, &writes);
      timeval slice{};
      slice.tv_usec = 50 * 1000;  // keeps the deadline honest
      const int ready = select(0, &reads, &writes, &errors, &slice);
      if (ready == SOCKET_ERROR) break;
      if (ready == 0) continue;
      if (FD_ISSET(sock, &errors)) break;
      if (sent < request.size() && FD_ISSET(sock, &writes)) {
        const int wrote =
            send(sock, request.data() + sent,
                 static_cast<int>(request.size() - sent), 0);
        if (wrote <= 0) break;
        sent += static_cast<std::size_t>(wrote);
        continue;
      }
      if (FD_ISSET(sock, &reads)) {
        const int got = recv(sock, buffer, sizeof(buffer), 0);
        if (got <= 0) break;
        response.append(buffer, static_cast<std::size_t>(got));
        // Status line first; anything else on this port is not the core.
        answered = response.rfind("HTTP/1.", 0) == 0;
        if (answered || response.size() > 64) break;
      }
    }
  }
  closesocket(sock);
  return answered;
}

/// TCP ports `pid` currently listens on. The core picks its own web port when
/// the helper passes no `--port` (the full product honours a persisted
/// `tcp_port`, and the isolated products probe forward from their default), so
/// the health probe cannot assume one; resolve it from the socket table. A
/// core also listens on its data port, so the caller tries each candidate.
std::vector<int> core_listen_ports(DWORD pid) {
  std::vector<int> ports;
  if (pid == 0) return ports;
  DWORD size = 0;
  if (GetExtendedTcpTable(nullptr, &size, FALSE, AF_INET,
                          TCP_TABLE_OWNER_PID_LISTENER, 0) !=
      ERROR_INSUFFICIENT_BUFFER) {
    return ports;
  }
  std::vector<char> buffer(size);
  if (GetExtendedTcpTable(buffer.data(), &size, FALSE, AF_INET,
                          TCP_TABLE_OWNER_PID_LISTENER, 0) != NO_ERROR) {
    return ports;
  }
  const auto* table =
      reinterpret_cast<const MIB_TCPTABLE_OWNER_PID*>(buffer.data());
  for (DWORD index = 0; index < table->dwNumEntries; ++index) {
    const MIB_TCPROW_OWNER_PID& row = table->table[index];
    if (row.dwOwningPid != pid) continue;
    const int port = ntohs(static_cast<u_short>(row.dwLocalPort));
    if (port <= 0 || port > 65535) continue;
    if (std::find(ports.begin(), ports.end(), port) == ports.end()) {
      ports.push_back(port);
    }
  }
  return ports;
}

/// Pick the first bindable port at or after this service's default. The
/// full product is not port-probed: it keeps its historical 28418 behaviour.
bool choose_core_port(int& port) {
  const int span = molink::service_paths::kLastIsolatedPort -
                   molink::service_paths::kFirstIsolatedPort + 1;
  const int start = g_paths.default_port;
  constexpr int kAttempts = 5;
  for (int attempt = 0; attempt < kAttempts; ++attempt) {
    const int candidate = molink::service_paths::kFirstIsolatedPort +
                          ((start - molink::service_paths::kFirstIsolatedPort +
                            attempt) %
                           span);
    if (!tcp_port_available(candidate)) continue;
    port = candidate;
    write_helper_log("core.port selected port=" + std::to_string(port) +
                     " service=" + utf8_text(g_paths.service_name));
    return true;
  }
  write_helper_log("core.port unavailable service=" +
                   utf8_text(g_paths.service_name) + " starts_at=" +
                   std::to_string(start) + " attempts=" +
                   std::to_string(kAttempts));
  return false;
}

DWORD own_session_id() {
  DWORD session = 0;
  if (ProcessIdToSessionId(GetCurrentProcessId(), &session)) return session;
  return 0;
}

DWORD active_console_session() { return WTSGetActiveConsoleSessionId(); }

struct core_candidate {
  bool scanned = false;
  DWORD pid = 0;
  std::wstring path;
};

/// The first running molink-core.exe this service may adopt, if any. A
/// previous core may still be around for a second after its helper was
/// killed; scanning for the image name catches that as well as a core started
/// by the desktop shell.
///
/// `require_own` is the ownership check that keeps the host-only helper from
/// adopting the full product's core: the executable's full path must be
/// <one of own_dirs>\molink-core.exe. When the path cannot be queried the
/// candidate is skipped rather than assumed to be ours. The full product
/// passes false to preserve its historical "reuse whatever core is running"
/// behaviour — but a core under the other product's install directory
/// (`...\moLinkHost\...` for the full build) is still refused, because the two
/// products share one machine and adopting each other's core means stopping
/// one product kills the other's listener (#553).
core_candidate find_existing_core(DWORD exclude_pid, DWORD only_session,
                                  const std::vector<std::wstring>& own_dirs,
                                  bool require_own, bool log_candidates) {
  core_candidate result;
  HANDLE snapshot = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
  if (snapshot == INVALID_HANDLE_VALUE) return result;
  result.scanned = true;
  PROCESSENTRY32W entry{};
  entry.dwSize = sizeof(entry);
  if (Process32FirstW(snapshot, &entry)) {
    do {
      if (entry.th32ProcessID == 0 ||
          entry.th32ProcessID == GetCurrentProcessId() ||
          entry.th32ProcessID == exclude_pid) {
        continue;
      }
      if (_wcsicmp(entry.szExeFile, kCoreExeName) != 0) continue;
      if (only_session != 0) {
        DWORD session = 0;
        if (!ProcessIdToSessionId(entry.th32ProcessID, &session) ||
            session != only_session) {
          continue;
        }
      }
      const std::wstring path = process_image_path(entry.th32ProcessID);
      const bool own = path_is_own_core(path, own_dirs);
      // A core under the other product's directory belongs to that product
      // even when this service does not require ownership. Without this the
      // full product's helper adopts the host-only core and stopping that
      // product then stops this one's listener (#553).
      const bool foreign = !own && path_is_under_other_product(path);
      const bool accepted = own || (!require_own && !foreign);
      if (log_candidates) {
        write_helper_log("core.adopt pid=" +
                         std::to_string(entry.th32ProcessID) + " path=" +
                         (path.empty() ? std::string("?") : utf8_text(path)) +
                         " own=" + (own ? "1" : "0") + " other=" +
                         (foreign ? "1" : "0") + " action=" +
                         (accepted ? "reuse" : "spawn"));
      }
      if (!accepted) continue;
      result.pid = entry.th32ProcessID;
      result.path = path;
      break;
    } while (Process32NextW(snapshot, &entry));
  }
  CloseHandle(snapshot);
  return result;
}

/// The helper must own a console for the core to inherit and for its
/// process-group Ctrl+Break to be deliverable. The service launches it with
/// CREATE_NO_WINDOW, which already yields a hidden console; allocate one only
/// if some other launcher did not.
bool ensure_hidden_console() {
  static int state = -1;  // -1 unknown, 0 unavailable, 1 ready
  if (state >= 0) return state == 1;
  if (GetConsoleCP() != 0) {
    state = 1;
    return true;
  }
  if (!AllocConsole()) {
    write_helper_log("AllocConsole failed error=" +
                     std::to_string(GetLastError()));
    state = 0;
    return false;
  }
  if (HWND window = GetConsoleWindow()) ShowWindow(window, SW_HIDE);
  write_helper_log("allocated a hidden console for core control events");
  state = 1;
  return true;
}

unsigned long long process_creation_ticks(HANDLE process) {
  if (process == nullptr) return 0;
  FILETIME creation{};
  FILETIME exit_time{};
  FILETIME kernel{};
  FILETIME user{};
  if (!GetProcessTimes(process, &creation, &exit_time, &kernel, &user)) {
    return 0;
  }
  return (static_cast<unsigned long long>(creation.dwHighDateTime) << 32) |
         creation.dwLowDateTime;
}

/// The service uses this to avoid killing an unrelated process after Windows
/// reuses the pid, so store the process creation time next to the pid.
void write_core_pid(DWORD pid, HANDLE process) {
  if (g_paths.core_pid.empty()) return;
  std::ofstream out(fs::path(g_paths.core_pid), std::ios::trunc);
  if (out) out << pid << " " << process_creation_ticks(process) << "\n";
}

void clear_core_pid() {
  if (g_paths.core_pid.empty()) return;
  DeleteFileW(g_paths.core_pid.c_str());
}

/// Publish the port chosen for the core this helper launched. The UI reads it
/// next to `core.path`/`core.pid`; an adopted core already has the file from
/// the helper that launched it, so this is only called from start_core.
void write_core_port(int port) {
  if (g_paths.core_port.empty() || port <= 0) return;
  std::ofstream out(fs::path(g_paths.core_port), std::ios::trunc);
  if (out) out << port << "\n";
}

class core_supervisor_backend final : public backend {
 public:
  core_supervisor_backend(std::atomic<bool>& running,
                          const restart_policy& policy)
      : running_(running),
        policy_(policy),
        session_(own_session_id()),
        own_dirs_(core_directories()),
        require_own_(!molink::service_paths::is_legacy_service(
            g_paths.service_name)),
        stop_event_(OpenEventW(SYNCHRONIZE, FALSE,
                               g_paths.helper_stop_event.c_str())),
        detach_event_(OpenEventW(SYNCHRONIZE, FALSE,
                                 g_paths.helper_detach_event.c_str())) {}

  ~core_supervisor_backend() override {
    close_core();
    if (external_ != nullptr) CloseHandle(external_);
    if (stop_event_ != nullptr) CloseHandle(stop_event_);
    if (detach_event_ != nullptr) CloseHandle(detach_event_);
    release_instance();
  }

  bool acquire_instance() override {
    // A short wait covers the service's stop-old-helper/start-new-helper
    // hand-off, where the previous mutex may still be closing.
    for (int attempt = 0; attempt < 10; ++attempt) {
      instance_ = CreateMutexW(nullptr, TRUE,
                               g_paths.supervisor_mutex.c_str());
      if (instance_ == nullptr) return false;
      if (GetLastError() != ERROR_ALREADY_EXISTS) return true;
      CloseHandle(instance_);
      instance_ = nullptr;
      if (stopping()) return false;
      Sleep(200);
    }
    write_helper_log("core supervisor mutex is held by another helper");
    return false;
  }

  void release_instance() override {
    if (instance_ == nullptr) return;
    ReleaseMutex(instance_);
    CloseHandle(instance_);
    instance_ = nullptr;
  }

  bool external_core_running() override {
    // `pid_` is our previous core after a crash. Its process object can still
    // be listed until close_core, and adopting it would count the same exit
    // twice.
    const core_candidate candidate =
        find_existing_core(pid_, session_, own_dirs_, require_own_, true);
    external_pid_ = candidate.pid;
    if (!candidate.scanned) {
      // A failed snapshot must not be read as "no core"; wait for the next
      // poll instead of launching a duplicate.
      write_helper_log("core scan failed, waiting");
      return true;
    }
    if (external_pid_ == 0) return false;
    external_ = OpenProcess(SYNCHRONIZE | PROCESS_QUERY_LIMITED_INFORMATION |
                                PROCESS_TERMINATE,
                            FALSE, external_pid_);
    if (external_ == nullptr) {
      // Try again with query rights only: we may not be allowed to terminate
      // it, but the service runs with more privileges and can use core.pid.
      external_ = OpenProcess(SYNCHRONIZE | PROCESS_QUERY_LIMITED_INFORMATION,
                              FALSE, external_pid_);
      write_helper_log("cannot fully open core pid=" +
                       std::to_string(external_pid_) +
                       " error=" + std::to_string(GetLastError()));
    }
    // Record it too: a session switch with a dead helper uses core.pid to
    // clean up a core this helper was only watching.
    write_core_pid(external_pid_, external_);
    return true;
  }

  bool wait_external_core(int timeout_ms, int& exit_code) override {
    const DWORD timeout = static_cast<DWORD>(timeout_ms);
    if (external_ == nullptr) {
      // The first scan could not open the core. Re-scan; once it is gone,
      // treat the disappearance as an abnormal exit so we launch our own.
      const core_candidate still =
          find_existing_core(pid_, session_, own_dirs_, require_own_, false);
      if (!still.scanned) {
        Sleep(timeout);
        return false;
      }
      if (still.pid == 0) {
        exit_code = 1;
        // Keep the pid excluded from the next scan until the process object
        // is fully reaped; otherwise the same exit can be counted twice.
        pid_ = external_pid_;
        external_pid_ = 0;
        clear_core_pid();
        return true;
      }
      // The snapshot recovered and the core is still there: adopt it.
      external_pid_ = still.pid;
      external_ = OpenProcess(SYNCHRONIZE | PROCESS_QUERY_LIMITED_INFORMATION |
                                  PROCESS_TERMINATE,
                              FALSE, external_pid_);
      if (external_ == nullptr) {
        external_ = OpenProcess(
            SYNCHRONIZE | PROCESS_QUERY_LIMITED_INFORMATION, FALSE,
            external_pid_);
      }
      write_core_pid(external_pid_, external_);
      if (external_ == nullptr) {
        Sleep(timeout);
        return false;
      }
    }
    if (WaitForSingleObject(external_, timeout) != WAIT_OBJECT_0) return false;
    DWORD code = 0;
    if (!GetExitCodeProcess(external_, &code)) code = 1;
    CloseHandle(external_);
    external_ = nullptr;
    pid_ = external_pid_;
    external_pid_ = 0;
    clear_core_pid();
    exit_code = static_cast<int>(code);
    return true;
  }

  bool start_core(std::string& error, unsigned long& pid) override {
    close_core();
    clear_core_pid();
    if (core_path_.empty()) {
      core_path_ = resolve_core_path();
      if (core_path_.empty()) {
        write_helper_log("molink-core.exe not found");
        error = "molink-core.exe not found";
        return false;
      }
      write_helper_log("core path=" + utf8(core_path_));
    }

    // The full product keeps the historical 28418 behaviour (including the
    // core's persisted tcp_port). Every other service must not fight it for
    // the port, so pick the first bindable port in the isolated block and
    // pass it explicitly.
    int core_port = 0;
    if (!molink::service_paths::is_legacy_service(g_paths.service_name) &&
        !choose_core_port(core_port)) {
      error = "no free core port for service";
      return false;
    }

    std::wstring command = L"\"" + core_path_ + L"\"";
    if (core_port > 0) {
      command += L" --port " + std::to_wstring(core_port);
    }
    std::vector<wchar_t> command_line(command.begin(), command.end());
    command_line.push_back(L'\0');

    STARTUPINFOW startup{};
    startup.cb = sizeof(startup);
    startup.dwFlags = STARTF_USESHOWWINDOW;
    startup.wShowWindow = SW_HIDE;

    const std::wstring workdir = fs::path(core_path_).parent_path().wstring();
    // The core inherits the helper's console. The helper is started with
    // CREATE_NO_WINDOW, so that console is hidden; inheriting it (rather than
    // giving the core its own) is what lets GenerateConsoleCtrlEvent reach
    // the core's process group for a graceful stop.
    const bool console_ready = ensure_hidden_console();
    // Without a console to inherit, suppress the core's console window; the
    // graceful Ctrl+Break stop is then unavailable and stop_core terminates.
    const DWORD creation =
        CREATE_NEW_PROCESS_GROUP | (console_ready ? 0 : CREATE_NO_WINDOW);

    HANDLE user_token = console_user_token();
    void* environment = nullptr;
    DWORD flags = creation;
    BOOL created = FALSE;
    if (user_token != nullptr) {
      if (CreateEnvironmentBlock(&environment, user_token, FALSE)) {
        flags |= CREATE_UNICODE_ENVIRONMENT;
      }
      created = CreateProcessAsUserW(
          user_token, core_path_.c_str(), command_line.data(), nullptr,
          nullptr, FALSE, flags, environment,
          workdir.empty() ? nullptr : workdir.c_str(), &startup, &process_);
      if (!created) {
        write_helper_log("CreateProcessAsUser failed error=" +
                   std::to_string(GetLastError()) + ", using helper token");
      }
    }
    if (!created) {
      if (environment != nullptr) {
        DestroyEnvironmentBlock(environment);
        environment = nullptr;
      }
      flags = creation;
      created = CreateProcessW(
          core_path_.c_str(), command_line.data(), nullptr, nullptr, FALSE,
          flags, nullptr, workdir.empty() ? nullptr : workdir.c_str(),
          &startup, &process_);
    }
    if (user_token != nullptr) CloseHandle(user_token);
    if (environment != nullptr) DestroyEnvironmentBlock(environment);

    if (!created) {
      error = "CreateProcess failed: " + std::to_string(GetLastError());
      process_ = PROCESS_INFORMATION{};
      return false;
    }
    CloseHandle(process_.hThread);
    process_.hThread = nullptr;
    pid_ = process_.dwProcessId;
    write_core_pid(pid_, process_.hProcess);
    if (core_port > 0) {
      write_core_port(core_port);
      write_helper_log("core started pid=" + std::to_string(pid_) +
                       " port=" + std::to_string(core_port));
    }
    pid = pid_;
    return true;
  }

  bool wait_core(int timeout_ms, int& exit_code) override {
    if (process_.hProcess == nullptr) {
      exit_code = 0;
      return true;
    }
    if (WaitForSingleObject(process_.hProcess,
                            static_cast<DWORD>(timeout_ms)) != WAIT_OBJECT_0) {
      return false;
    }
    DWORD code = 0;
    if (!GetExitCodeProcess(process_.hProcess, &code)) code = 1;
    exit_code = static_cast<int>(code);
    clear_core_pid();
    return true;
  }

  /// Only the child this helper launched is watched: a core the desktop shell
  /// owns keeps its own lifetime, and killing it here would drop the shell's
  /// session (the service already refuses to adopt one it did not start).
  bool core_responsive() override {
    if (process_.hProcess == nullptr) return true;
    if (core_port_ > 0 && core_answers_http(core_port_, 300)) return true;
    core_port_ = 0;
    for (int port : core_listen_ports(process_.dwProcessId)) {
      if (!core_answers_http(port, 300)) continue;
      core_port_ = port;
      return true;
    }
    return false;
  }

  int stop_core() override {
    if (process_.hProcess != nullptr) {
      const int code = stop_handle(process_.hProcess, pid_, true);
      // Leave core.pid behind if the core refused to die: the service uses it
      // to clean up before the new session's helper starts.
      if (WaitForSingleObject(process_.hProcess, 0) == WAIT_OBJECT_0) {
        clear_core_pid();
      }
      close_core();
      return code;
    }
    if (external_ != nullptr) {
      // A core we did not launch (the desktop shell's) must still be stopped
      // when the console moves away from this helper.
      const int code = stop_handle(external_, external_pid_, false);
      if (WaitForSingleObject(external_, 0) == WAIT_OBJECT_0) {
        clear_core_pid();
      }
      CloseHandle(external_);
      external_ = nullptr;
      external_pid_ = 0;
      return code;
    }
    if (external_pid_ != 0) {
      // We could not open it, so we cannot stop it. Leave core.pid for the
      // service, which validates the creation time before terminating.
      write_helper_log("cannot stop unopened core pid=" +
                       std::to_string(external_pid_));
      return 0;
    }
    clear_core_pid();
    return 0;
  }

  bool stopping() override {
    if (!running_.load()) return true;
    if (stop_event_ != nullptr &&
        WaitForSingleObject(stop_event_, 0) == WAIT_OBJECT_0) {
      if (!stop_requested_) {
        stop_requested_ = true;
        write_helper_log("helper stop requested");
      }
      return true;
    }
    if (detach_requested()) {
      if (!detach_logged_) {
        detach_logged_ = true;
        write_helper_log("helper detach requested");
      }
      return true;
    }
    // A console switch is handled by the service, which disables
    // SERVICE_CONTROL_STOP before it asks us to stop. Acting on the session
    // change first would let the old core's shutdown stop the service before
    // the new helper can be launched. Give the service a few seconds to send
    // its stop event, then fall back so a dead service cannot strand the old
    // helper in the old session.
    return session_changed();
  }

  bool detach_requested() override {
    return detach_event_ != nullptr &&
           WaitForSingleObject(detach_event_, 0) == WAIT_OBJECT_0;
  }

  void sleep_interruptible(int64_t ms) override {
    const int64_t step =
        std::max<int64_t>(policy_.poll_interval_ms, static_cast<int64_t>(50));
    for (int64_t slept = 0; slept < ms; slept += step) {
      if (stopping()) return;
      const int64_t remaining = ms - slept;
      // Parenthesised: windows.h defines min/max as macros, and `std::min(`
      // then parses as `std::(` under MSVC (C2589).
      Sleep(static_cast<DWORD>((std::min)(step, remaining)));
    }
  }

  void log_service(const std::string& line) override {
    write_service_log(line);
  }

  void log_app_exit(int code, const std::string& reason) override {
    std::vector<diag_field> fields;
    fields.push_back({"reason", reason});
    fields.push_back({"code", std::to_string(code)});
    fields.push_back({"supervisor", "helper"});
    molink::diag().log(molink::diag_level::info, "app.exit", std::string(),
                       fields);
  }

 private:
  static std::string utf8(const std::wstring& value) {
    if (value.empty()) return std::string();
    const int size = WideCharToMultiByte(CP_UTF8, 0, value.data(),
                                         static_cast<int>(value.size()),
                                         nullptr, 0, nullptr, nullptr);
    if (size <= 0) return std::string();
    std::string out(static_cast<std::size_t>(size), '\0');
    WideCharToMultiByte(CP_UTF8, 0, value.data(),
                        static_cast<int>(value.size()), out.data(), size,
                        nullptr, nullptr);
    return out;
  }

  HANDLE console_user_token() {
    if (session_ == 0 || session_ == 0xFFFFFFFF) return nullptr;
    HANDLE token = nullptr;
    if (!WTSQueryUserToken(session_, &token)) {
      write_helper_log("no console user token in session " +
                 std::to_string(session_) +
                 " error=" + std::to_string(GetLastError()) +
                 ", running the core as the helper");
      return nullptr;
    }
    return token;
  }


  int stop_handle(HANDLE process, DWORD pid, bool same_console) {
    bool signaled = false;
    if (same_console) {
      // The core inherited this process's console, so the process group is on
      // a console we are already attached to.
      signaled = GenerateConsoleCtrlEvent(CTRL_BREAK_EVENT, pid) != 0;
    } else {
      // An adopted core may have its own console. We are stopping for good,
      // so detaching from ours to borrow theirs is safe.
      FreeConsole();
      if (AttachConsole(pid)) {
        signaled = GenerateConsoleCtrlEvent(CTRL_BREAK_EVENT, pid) != 0;
        FreeConsole();
      } else {
        signaled = GenerateConsoleCtrlEvent(CTRL_BREAK_EVENT, pid) != 0;
      }
    }
    write_helper_log(std::string("core stop signal pid=") + std::to_string(pid) +
                     (signaled ? " sent" : " unavailable"));

    DWORD wait =
        WaitForSingleObject(process, static_cast<DWORD>(policy_.stop_grace_ms));
    if (wait != WAIT_OBJECT_0) {
      write_helper_log("core did not stop in " +
                       std::to_string(policy_.stop_grace_ms) +
                       "ms, terminating pid=" + std::to_string(pid));
      if (!TerminateProcess(process, 1)) {
        write_helper_log("TerminateProcess failed error=" +
                         std::to_string(GetLastError()));
      }
      WaitForSingleObject(process, 2000);
    }
    DWORD code = 0;
    if (!GetExitCodeProcess(process, &code)) code = 1;
    return static_cast<int>(code);
  }

  void close_core() {
    if (process_.hThread != nullptr) {
      CloseHandle(process_.hThread);
      process_.hThread = nullptr;
    }
    if (process_.hProcess != nullptr) {
      CloseHandle(process_.hProcess);
      process_.hProcess = nullptr;
    }
    process_.dwProcessId = 0;
    pid_ = 0;
  }

  bool session_changed() {
    if (session_ == 0 || session_ == 0xFFFFFFFF) return false;
    const DWORD active = active_console_session();
    if (active == 0xFFFFFFFF || active == session_) return false;
    const ULONGLONG now = GetTickCount64();
    if (!session_change_logged_) {
      session_change_logged_ = true;
      session_change_tick_ = now;
      write_helper_log(
          "session changed " + std::to_string(session_) + " -> " +
          std::to_string(active) +
          (stop_event_ != nullptr ? ", waiting for the service"
                                  : ", stopping core"));
    }
    if (stop_event_ != nullptr && now - session_change_tick_ < 5000) {
      return false;
    }
    return true;
  }

  std::atomic<bool>& running_;
  restart_policy policy_;
  DWORD session_ = 0;
  std::vector<std::wstring> own_dirs_;
  /// The full product (moLinkSession) reuses any running core; every other
  /// service only adopts a core whose image lives in one of own_dirs_.
  bool require_own_ = false;
  HANDLE stop_event_ = nullptr;
  HANDLE detach_event_ = nullptr;
  HANDLE instance_ = nullptr;
  HANDLE external_ = nullptr;
  DWORD external_pid_ = 0;
  PROCESS_INFORMATION process_{};
  DWORD pid_ = 0;
  /// Web port of the core this helper launched, resolved from its listening
  /// sockets by the health probe.
  int core_port_ = 0;
  std::wstring core_path_;
  bool stop_requested_ = false;
  bool detach_logged_ = false;
  bool session_change_logged_ = false;
  ULONGLONG session_change_tick_ = 0;
};

}  // namespace

std::unique_ptr<backend> make_core_supervisor(std::atomic<bool>& running,
                                              const restart_policy& policy,
                                              std::wstring service_name) {
  // Resolve the service's directory, logs and object names before the backend
  // opens its events and mutex. molink-helper's main() has already logged the
  // service.name/data_dir/supervisor line after parsing --name.
  g_paths =
      molink::service_paths::resolve(env_var(L"ProgramData"), service_name);
  // These are already held by LocalSystem; enabling them lets the helper ask
  // WTS for the console user's token and create the global objects the
  // service and helper share.
  enable_privilege(L"SeTcbPrivilege");
  enable_privilege(L"SeAssignPrimaryTokenPrivilege");
  enable_privilege(L"SeIncreaseQuotaPrivilege");
  enable_privilege(L"SeCreateGlobalPrivilege");
  // Needed to stop a core started by another account or session.
  enable_privilege(L"SeDebugPrivilege");
  return std::make_unique<core_supervisor_backend>(running, policy);
}

}  // namespace supervisor
}  // namespace molink
