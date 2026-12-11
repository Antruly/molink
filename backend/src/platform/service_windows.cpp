// Windows backend of the optional LocalSystem helper. The core talks to it
// through the Service Control Manager; installing/uninstalling goes through
// the helper's own --install/--uninstall switches, elevated through the shell.
// Everything here is a Win32 call, so this file is the only place the Windows
// service semantics are spelled out.

#if defined(_WIN32)

#include "platform/service_backend.h"

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <shellapi.h>

#include <cstdint>
#include <iterator>
#include <string>
#include <vector>

#include "service_control.h"
#include "platform/paths.h"

namespace molink::platform {
namespace {

/// The service name is ASCII, so widening byte by byte is enough and avoids a
/// code-page round trip that would change it under a non-Latin locale.
std::wstring wide_ascii(const std::string& value) {
  return std::wstring(value.begin(), value.end());
}

std::wstring service_name() {
  return wide_ascii(session_service_name(host_only_product()));
}

/// `\\.\pipe\molink-session` for the full product, a product-scoped name for
/// host-only: two services listening on one pipe name split connections and a
/// command meant for one product can reach the other.
std::wstring session_pipe() {
  return wide_ascii(session_pipe_name(host_only_product()));
}

std::string utf8(const std::wstring& value) {
  if (value.empty()) return std::string();
  const int length = WideCharToMultiByte(
      CP_UTF8, 0, value.c_str(), static_cast<int>(value.size()), nullptr, 0,
      nullptr, nullptr);
  if (length <= 0) return std::string();
  std::string out(static_cast<std::size_t>(length), '\0');
  WideCharToMultiByte(CP_UTF8, 0, value.c_str(),
                      static_cast<int>(value.size()), out.data(), length,
                      nullptr, nullptr);
  return out;
}

std::wstring expected_service_executable() {
  wchar_t base[MAX_PATH * 2] = {};
  const DWORD length = GetEnvironmentVariableW(
      L"ProgramData", base, static_cast<DWORD>(std::size(base)));
  if (length == 0 || length >= std::size(base)) return std::wstring();
  std::wstring path(base, length);
  while (!path.empty() && (path.back() == L'\\' || path.back() == L'/')) {
    path.pop_back();
  }
  if (path.empty()) return std::wstring();
  const std::string leaf =
      product_path_names(os_family::windows, host_only_product()).data;
  return path + L"\\" + wide_ascii(leaf) + L"\\service\\molink-service.exe";
}

std::wstring registered_service_executable(SC_HANDLE service) {
  DWORD needed = 0;
  QueryServiceConfigW(service, nullptr, 0, &needed);
  if (needed == 0) return std::wstring();
  std::vector<BYTE> buffer(needed);
  auto* config = reinterpret_cast<QUERY_SERVICE_CONFIGW*>(buffer.data());
  if (!QueryServiceConfigW(service, config, needed, &needed)) {
    return std::wstring();
  }
  if (config->lpBinaryPathName == nullptr) return std::wstring();
  std::wstring path(config->lpBinaryPathName);
  while (!path.empty() && (path.front() == L'"' || path.front() == L' ')) {
    path.erase(path.begin());
  }
  while (!path.empty() &&
         (path.back() == L'"' || path.back() == L' ' || path.back() == L'\t')) {
    path.pop_back();
  }
  return path;
}

bool process_is_elevated() {
  HANDLE token = nullptr;
  if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &token)) {
    return false;
  }
  TOKEN_ELEVATION elevation{};
  DWORD size = 0;
  const BOOL ok = GetTokenInformation(token, TokenElevation, &elevation,
                                      sizeof(elevation), &size);
  CloseHandle(token);
  return ok != 0 && elevation.TokenIsElevated != 0;
}

std::wstring service_executable() {
  wchar_t path[MAX_PATH * 4] = {};
  const DWORD length = GetModuleFileNameW(nullptr, path, static_cast<DWORD>(
                                                    std::size(path)));
  if (length == 0) return std::wstring();
  std::wstring exe(path, length);
  const std::size_t slash = exe.find_last_of(L"\\/");
  if (slash == std::wstring::npos) return std::wstring();
  return exe.substr(0, slash + 1) + L"molink-service.exe";
}

bool run_elevated(const wchar_t* verb, const std::string& args,
                  std::string& err) {
  const std::wstring exe = service_executable();
  if (exe.empty() || GetFileAttributesW(exe.c_str()) == INVALID_FILE_ATTRIBUTES) {
    err = "molink-service.exe is not installed next to the core";
    return false;
  }
  const std::wstring wide_args(args.begin(), args.end());
  const HINSTANCE result = ShellExecuteW(nullptr, verb, exe.c_str(),
                                         wide_args.c_str(), nullptr, SW_HIDE);
  const auto code = reinterpret_cast<std::intptr_t>(result);
  if (code <= 32) {
    // The shell returns a code instead of a handle; 5 is access denied and
    // 1223 is a cancelled UAC prompt. Naming the code is what makes
    // "Service action failed" diagnosable from the activity log.
    switch (code) {
      case 5:
        err = "access denied while starting the service helper (ERROR_ACCESS_DENIED)";
        break;
      case 1223:
        err = "the elevation prompt was cancelled (ERROR_CANCELLED)";
        break;
      case 2:
        err = "the service helper could not be found (ERROR_FILE_NOT_FOUND)";
        break;
      case 31:
        err = "no shell association for the service helper (ERROR_GEN_FAILURE)";
        break;
      default:
        err = "could not start the elevated service helper (shell code " +
              std::to_string(static_cast<long long>(code)) + ")";
        break;
    }
    return false;
  }
  return true;
}

}  // namespace

bool running_in_console_session() {
  DWORD session = 0;
  const DWORD console = WTSGetActiveConsoleSessionId();
  return ProcessIdToSessionId(GetCurrentProcessId(), &session) != 0 &&
         session == console;
}

service_status_info query_session_service() {
  service_status_info info;
  info.available = true;
  info.platform = "windows";
  info.elevated = process_is_elevated();
  const std::wstring expected = expected_service_executable();
  info.expected_path = utf8(expected);
  SC_HANDLE manager = OpenSCManagerW(nullptr, nullptr, SC_MANAGER_CONNECT);
  if (manager == nullptr) {
    info.error = "OpenSCManager failed";
    return info;
  }
  SC_HANDLE service =
      OpenServiceW(manager, service_name().c_str(),
                   SERVICE_QUERY_STATUS | SERVICE_QUERY_CONFIG);
  if (service == nullptr) {
    const DWORD code = GetLastError();
    if (code != ERROR_SERVICE_DOES_NOT_EXIST) {
      info.error = "OpenService failed";
    }
    CloseServiceHandle(manager);
    return info;
  }
  SERVICE_STATUS status{};
  if (QueryServiceStatus(service, &status)) {
    info.installed = true;
    info.running = status.dwCurrentState == SERVICE_RUNNING;
    const std::wstring registered = registered_service_executable(service);
    info.registered_path = utf8(registered);
    const bool exists =
        !registered.empty() &&
        GetFileAttributesW(registered.c_str()) != INVALID_FILE_ATTRIBUTES;
    info.stale = service_status_is_stale(info.registered_path,
                                         info.expected_path, exists);
  } else {
    info.error = "QueryServiceStatus failed";
  }
  CloseServiceHandle(service);
  CloseServiceHandle(manager);
  return info;
}

bool start_session_service(std::string& err) {
  SC_HANDLE manager = OpenSCManagerW(nullptr, nullptr, SC_MANAGER_CONNECT);
  if (manager == nullptr) {
    err = "OpenSCManager failed";
    return false;
  }
  SC_HANDLE service =
      OpenServiceW(manager, service_name().c_str(), SERVICE_START);
  if (service == nullptr) {
    err = "service is not installed";
    CloseServiceHandle(manager);
    return false;
  }
  BOOL ok = FALSE;
  for (int attempt = 0; attempt < 4; ++attempt) {
    if (StartServiceW(service, 0, nullptr) ||
        GetLastError() == ERROR_SERVICE_ALREADY_RUNNING) {
      ok = TRUE;
      break;
    }
    Sleep(300);
  }
  if (!ok) err = "StartService failed";
  CloseServiceHandle(service);
  CloseServiceHandle(manager);
  return ok != 0;
}

bool stop_session_service(std::string& err) {
  SC_HANDLE manager = OpenSCManagerW(nullptr, nullptr, SC_MANAGER_CONNECT);
  if (manager == nullptr) {
    err = "OpenSCManager failed";
    return false;
  }
  SC_HANDLE service =
      OpenServiceW(manager, service_name().c_str(), SERVICE_STOP);
  if (service == nullptr) {
    err = "service is not installed";
    CloseServiceHandle(manager);
    return false;
  }
  SERVICE_STATUS status{};
  const BOOL ok = ControlService(service, SERVICE_CONTROL_STOP, &status);
  if (!ok && GetLastError() != ERROR_SERVICE_NOT_ACTIVE) {
    err = "ControlService(stop) failed";
  }
  CloseServiceHandle(service);
  CloseServiceHandle(manager);
  return ok != 0 || GetLastError() == ERROR_SERVICE_NOT_ACTIVE;
}

bool restart_session_service(std::string& err) {
  // "Restart" on a host whose service was never installed used to stop a
  // service that does not exist and then fail with a misleading "start"
  // error. Installs are what the button means in that state.
  if (!query_session_service().installed) return install_session_service(err);
  stop_session_service(err);
  for (int i = 0; i < 30; ++i) {
    if (!query_session_service().running) break;
    Sleep(100);
  }
  return start_session_service(err);
}

bool send_secure_attention(std::string& err) {
  const std::wstring pipe_path = session_pipe();
  HANDLE pipe = CreateFileW(pipe_path.c_str(), GENERIC_READ | GENERIC_WRITE, 0,
                            nullptr, OPEN_EXISTING, 0, nullptr);
  if (pipe == INVALID_HANDLE_VALUE) {
    err = "the session service is not running";
    return false;
  }
  DWORD mode = PIPE_READMODE_MESSAGE;
  SetNamedPipeHandleState(pipe, &mode, nullptr, nullptr);
  const char command[] = "sas";
  DWORD written = 0;
  if (!WriteFile(pipe, command, 3, &written, nullptr)) {
    err = "could not ask the service for Ctrl+Alt+Del";
    CloseHandle(pipe);
    return false;
  }
  char buffer[256] = {};
  DWORD read = 0;
  ReadFile(pipe, buffer, sizeof(buffer) - 1, &read, nullptr);
  CloseHandle(pipe);
  if (read == 0) {
    err = "the session service did not reply";
    return false;
  }
  const std::string reply(buffer, read);
  if (reply.find("\"ok\":true") == std::string::npos) {
    err = "Ctrl+Alt+Del was rejected: " + reply;
    return false;
  }
  return true;
}

bool install_session_service(std::string& err) {
  return run_elevated(L"runas", "--install", err);
}

bool uninstall_session_service(std::string& err) {
  return run_elevated(L"runas", "--uninstall", err);
}

}  // namespace molink::platform

#endif  // defined(_WIN32)
