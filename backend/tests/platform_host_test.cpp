// The host-process facts the API and startup summary now share: the pid, the
// OS session, the LocalSystem session helper conversation, and the virtual-file
// clipboard ownership rule. Each CI host checks its own answer, so the Windows-only
// paths are exercised by windows-core rather than assumed.
#include <cstdio>
#include <cstdlib>
#include <string>

#include "platform/host.h"

#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <process.h>
#include <windows.h>
#else
#include <unistd.h>
#endif

namespace {

using namespace molink;

int checks = 0;
int failures = 0;

void expect(bool value, const char* description) {
  ++checks;
  if (value) return;
  ++failures;
  std::fprintf(stderr, "FAIL: %s\n", description);
}

void expect_eq_string(const std::string& actual, const std::string& wanted,
                      const char* description) {
  ++checks;
  if (actual == wanted) return;
  ++failures;
  std::fprintf(stderr, "FAIL: %s (got \"%s\", wanted \"%s\")\n", description,
               actual.c_str(), wanted.c_str());
}

}  // namespace

int main() {
  // pid: positive, equal to the OS answer, and stable across calls (a helper
  // that re-read it per call must not drift).
  const long pid = platform::process_id();
  expect(pid > 1, "process_id is a real pid");
#if defined(_WIN32)
  expect(pid == static_cast<long>(_getpid()), "process_id matches _getpid");
#else
  expect(pid == static_cast<long>(::getpid()), "process_id matches getpid");
#endif
  expect(platform::process_id() == pid, "process_id is stable across calls");

  // Session id: the value a shell compares before adopting a running core. Off
  // Windows there is no Windows-style session and the answer is 0; on Windows
  // it is whatever the OS reports for this process, read through the same API.
  const std::uint32_t session = platform::process_session_id();
#if defined(_WIN32)
  DWORD reported = 0;
  expect(ProcessIdToSessionId(GetCurrentProcessId(), &reported) != 0,
         "the OS reports a session for this process");
  expect(session == static_cast<std::uint32_t>(reported),
         "process_session_id matches ProcessIdToSessionId");
#else
  expect(session == 0, "process_session_id is 0 off Windows");
#endif
  expect(platform::process_session_id() == session,
         "process_session_id is stable across calls");

  // Session helper: every platform answers with one JSON object. Off Windows
  // the answer is the exact marker the /api session routes have always
  // returned, because the feature does not exist there.
  const std::string answer = platform::session_command("sessions");
  expect(!answer.empty() && answer.front() == '{' && answer.back() == '}',
         "session_command returns a JSON object");
  expect(answer.find("\"ok\"") != std::string::npos,
         "session_command answer carries an ok field");
#if defined(_WIN32)
  // No assumption about the helper being installed: either the real answer or
  // the unavailable marker is acceptable, but it must be one of ours.
  expect(answer.find("\"error\"") != std::string::npos ||
             answer.find("\"sessions\"") != std::string::npos ||
             answer.find("\"ok\":true") != std::string::npos,
         "session_command answer is well formed on Windows");
#else
  expect_eq_string(answer,
                   R"({"ok":false,"available":false,"error":"windows_only"})",
                   "session_command reports windows_only off Windows");
  expect_eq_string(platform::session_command("attach 1"), answer,
                   "every command answers windows_only off Windows");
#endif

  // Virtual-file clipboard ownership: only the Windows backend installs its
  // own OLE object; every other backend hands real paths to the shell.
#if defined(_WIN32)
  expect(platform::clipboard_virtual_files_owned_by_backend(),
         "Windows clipboard backend owns virtual files");
#else
  expect(!platform::clipboard_virtual_files_owned_by_backend(),
         "non-Windows clipboard backend leaves virtual files to the caller");
#endif

  // Device name: the default label the settings file and the directory listing
  // show. Non-empty everywhere, stable across calls, and equal to what the OS
  // reports on this host.
  const std::string device = platform::device_name();
  expect(!device.empty(), "device_name is never empty");
  expect(device.find('\0') == std::string::npos, "device_name carries no NUL");
  expect(device.find_first_not_of(" \t\r\n") != std::string::npos,
         "device_name is not whitespace only");
  expect(device == platform::device_name(), "device_name is stable across calls");
#if defined(_WIN32)
  {
    const char* computer = std::getenv("COMPUTERNAME");
    if (computer != nullptr && computer[0] != '\0') {
      expect(device == computer, "device_name matches COMPUTERNAME");
    }
  }
#else
  {
    char host[256] = {};
    if (::gethostname(host, sizeof(host) - 1) == 0 && host[0] != '\0') {
      expect(device == host, "device_name matches gethostname");
    }
  }
#endif

  // Pure fallback chain, asserted identically on every host so the Windows
  // branch cannot rot into compile-only code.
  expect_eq_string(platform::device_name_from(nullptr, std::string()),
                   "moLink", "no name at all falls back to moLink");
  expect_eq_string(platform::device_name_from("", "studio"),
                   "studio", "empty COMPUTERNAME falls through to host name");
  expect_eq_string(platform::device_name_from("  \t ", "studio"), "studio",
                   "whitespace-only COMPUTERNAME counts as missing");
  expect_eq_string(platform::device_name_from(nullptr, "  studio  "), "studio",
                   "host name is trimmed");
  expect_eq_string(platform::device_name_from("  zhuweiye-pc ", "studio"),
                   "zhuweiye-pc", "COMPUTERNAME wins and is trimmed");
  expect_eq_string(platform::device_name_from(nullptr, "   "), "moLink",
                   "whitespace-only host name falls back to moLink");

  std::printf("platform_host: %d checks, %d failures\n", checks, failures);
  return failures == 0 ? 0 : 1;
}
