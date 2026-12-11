#include "platform/host.h"

#include "platform/paths.h"

#include <cstdlib>
#include <string>

#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <process.h>
#include <windows.h>
#else
#include <unistd.h>
#endif

namespace molink::platform {
namespace {

/// Same bytes api.cpp used to inline for the non-Windows case.
constexpr const char* kSessionUnavailable =
    R"({"ok":false,"available":false,"error":"windows_only"})";

/// Trims surrounding whitespace and treats an all-whitespace value as missing.
/// A name that only differs by padding would otherwise reach the settings file
/// and the directory listing with stray spaces.
std::string usable_name(const char* raw) {
  if (raw == nullptr) return std::string();
  const std::string text(raw);
  const std::size_t first = text.find_first_not_of(" \t\r\n");
  if (first == std::string::npos) return std::string();
  const std::size_t last = text.find_last_not_of(" \t\r\n");
  return text.substr(first, last - first + 1);
}

}  // namespace

long process_id() {
#if defined(_WIN32)
  return static_cast<long>(_getpid());
#else
  return static_cast<long>(::getpid());
#endif
}

std::uint32_t process_session_id() {
#if defined(_WIN32)
  DWORD id = 0;
  if (ProcessIdToSessionId(GetCurrentProcessId(), &id) == 0) return 0;
  return static_cast<std::uint32_t>(id);
#else
  // POSIX has no Windows-style session; 0 means "not applicable", and the
  // shells only compare this on Windows.
  return 0;
#endif
}

std::string session_command(const std::string& command) {
#if defined(_WIN32)
  const std::string pipe_name = session_pipe_name(host_only_product());
  const std::wstring wide_pipe(pipe_name.begin(), pipe_name.end());
  HANDLE pipe = CreateFileW(wide_pipe.c_str(),
                            GENERIC_READ | GENERIC_WRITE, 0, nullptr,
                            OPEN_EXISTING, 0, nullptr);
  if (pipe == INVALID_HANDLE_VALUE) {
    return R"({"ok":false,"available":false,"error":"service_unavailable"})";
  }
  DWORD mode = PIPE_READMODE_MESSAGE;
  SetNamedPipeHandleState(pipe, &mode, nullptr, nullptr);
  DWORD written = 0;
  WriteFile(pipe, command.data(), static_cast<DWORD>(command.size()), &written,
            nullptr);
  char buffer[64 * 1024] = {};
  DWORD read = 0;
  ReadFile(pipe, buffer, sizeof(buffer) - 1, &read, nullptr);
  CloseHandle(pipe);
  return read > 0 ? std::string(buffer, read)
                  : R"({"ok":false,"error":"no_response"})";
#else
  (void)command;
  return kSessionUnavailable;
#endif
}

bool clipboard_virtual_files_owned_by_backend() {
#if defined(_WIN32)
  return true;
#else
  return false;
#endif
}

std::string device_name_from(const char* computer_name,
                             const std::string& host_name) {
  std::string name = usable_name(computer_name);
  if (name.empty()) name = usable_name(host_name.c_str());
  if (name.empty()) return std::string("moLink");
  return name;
}

std::string device_name() {
#if defined(_WIN32)
  // COMPUTERNAME is what the settings file and the directory listing have
  // always shown; no wide-character variant is needed because the value is
  // surfaced as an opaque label, not used as a path.
  return device_name_from(std::getenv("COMPUTERNAME"), std::string());
#else
  char host[256] = {};
  const bool ok = ::gethostname(host, sizeof(host) - 1) == 0;
  return device_name_from(nullptr, ok ? std::string(host) : std::string());
#endif
}

}  // namespace molink::platform
