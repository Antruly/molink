#include "platform/host.h"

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
  HANDLE pipe = CreateFileW(L"\\\\.\\pipe\\molink-session",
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

}  // namespace molink::platform
