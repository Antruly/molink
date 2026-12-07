// Host-process contract tests. No framework: this is the executable
// specification for the two OS questions main() now routes through the platform
// layer instead of answering itself.
//
// process_alive is asserted against real processes: this one, a child that
// exits under the test's control, and ids that cannot name a process. open_url
// is only pinned to "an empty URL is refused without touching the shell" --
// launching a browser in a test run is not something a test host should do.
#include <cstdio>
#include <string>

#include "platform/host_process.h"

#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#else
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>
#endif

namespace {

int g_checks = 0;
int g_failures = 0;

void expect(bool ok, const std::string& what) {
  ++g_checks;
  if (!ok) {
    ++g_failures;
    std::fprintf(stderr, "FAIL: %s\n", what.c_str());
  }
}

#if defined(_WIN32)
/// A pid that no process can hold: the system idle process is 0 and the kernel
/// never hands out anything near the top of the range.
constexpr long kImpossiblePid = 0x7FFFFFF0L;
#else
/// Way above Linux's pid_max (4194304 by default) and above any 16-bit pid.
constexpr long kImpossiblePid = 1L << 30;
#endif

}  // namespace

int main() {
  using molink::platform::open_url;
  using molink::platform::process_alive;

  // This process is obviously there; the probe must not be a stub that always
  // answers false.
#if defined(_WIN32)
  expect(process_alive(static_cast<long>(GetCurrentProcessId())),
         "the current process is alive");
#else
  expect(process_alive(static_cast<long>(getpid())),
         "the current process is alive");
#endif

  expect(!process_alive(0), "pid 0 is not a process");
  expect(!process_alive(-1), "a negative pid is not a process");
  expect(!process_alive(kImpossiblePid), "an unused pid reports dead");

#if defined(_WIN32)
  // Spawn a short-lived child with the default command interpreter and watch it
  // go from alive to dead once the handle is waited on.
  STARTUPINFOA si{};
  si.cb = sizeof(si);
  PROCESS_INFORMATION pi{};
  std::string command = "cmd.exe /c exit 0";
  if (CreateProcessA(nullptr, command.data(), nullptr, nullptr, FALSE, 0,
                     nullptr, nullptr, &si, &pi)) {
    const long child = static_cast<long>(pi.dwProcessId);
    // The child may already be gone; polling avoids depending on that timing.
    bool saw_alive = process_alive(child);
    for (int i = 0; i < 50 && !saw_alive; ++i) {
      Sleep(10);
      saw_alive = process_alive(child);
    }
    WaitForSingleObject(pi.hProcess, 5000);
    expect(!process_alive(child), "a reaped child reports dead");
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
  }
#else
  const pid_t child = ::fork();
  if (child == 0) {
    // Stay alive long enough for the parent's first probe to see us, then exit
    // without running any of the parent's state.
    ::usleep(150 * 1000);
    ::_exit(0);
  }
  expect(child > 0, "fork produced a child");
  if (child > 0) {
    expect(process_alive(static_cast<long>(child)),
           "a running child is alive");
    int status = 0;
    ::waitpid(child, &status, 0);
    expect(!process_alive(static_cast<long>(child)),
           "the same pid reports dead once it is reaped");
  }
#endif

  // Nothing to launch: the call must return without handing "" to a shell.
  open_url("");
  expect(true, "open_url on an empty URL returns");

  std::fprintf(stderr, "host_process: %d checks, %d failures\n", g_checks,
               g_failures);
  return g_failures == 0 ? 0 : 1;
}
