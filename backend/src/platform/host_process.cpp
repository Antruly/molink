#include "platform/host_process.h"

#include <cerrno>
#include <cstdlib>

#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <shellapi.h>
#else
#include <csignal>
#include <sys/types.h>
#include <unistd.h>
#endif

namespace molink::platform {

bool process_alive(long pid) {
#if defined(_WIN32)
  if (pid <= 0) return false;
  HANDLE h = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE,
                         static_cast<DWORD>(pid));
  if (h == nullptr) return false;
  DWORD code = 0;
  const bool ok = GetExitCodeProcess(h, &code) != 0 && code == STILL_ACTIVE;
  CloseHandle(h);
  return ok;
#else
  if (pid <= 0) return false;
  // Signal 0 performs the permission and existence checks without delivering
  // anything. EPERM still means the process exists.
  return ::kill(static_cast<pid_t>(pid), 0) == 0 || errno == EPERM;
#endif
}

void open_url(const std::string& url) {
#if defined(_WIN32)
  // ShellExecuteA on a local http URL is the default-browser launch; it does
  // not block the core.
  ShellExecuteA(nullptr, "open", url.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
#elif defined(__APPLE__)
  const std::string command = "open '" + url + "' >/dev/null 2>&1 &";
  const int launched = std::system(command.c_str());
  (void)launched;
#else
  const std::string command = "xdg-open '" + url + "' >/dev/null 2>&1 &";
  const int launched = std::system(command.c_str());
  (void)launched;
#endif
}

}  // namespace molink::platform
