// Process-preparation contract tests. No framework: this is the executable
// specification for the platform entry point main() now calls instead of
// carrying the Win32 console and DPI blocks itself.
//
// On Windows each host checks its own answer: the console code page really is
// UTF-8 where a console exists, and the process really is per-monitor DPI
// aware afterwards. Off Windows the call is a no-op and only the bookkeeping
// is pinned down. Running this on windows-core is what keeps the Win32 half
// from being compile-only.
#include <cstdio>
#include <string>

#include "platform/process.h"

#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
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
/// DPI_AWARENESS_PER_MONITOR_AWARE from the Windows 10 SDK; spelled out so
/// the test keeps building against an older SDK the shipped binary supports.
constexpr int kPerMonitorAware = 2;

using get_thread_dpi_ctx_fn = void*(WINAPI*)();
using get_awareness_fn = int(WINAPI*)(void*);

/// What the OS says this thread's window would be aware of, or -1 when the
/// API is absent (Windows 8.1 and older, where prepare_process falls back to
/// the system-DPI API and there is nothing to query).
int thread_dpi_awareness() {
  HMODULE user32 = GetModuleHandleW(L"user32.dll");
  if (user32 == nullptr) return -1;
  auto get_ctx = reinterpret_cast<get_thread_dpi_ctx_fn>(
      GetProcAddress(user32, "GetThreadDpiAwarenessContext"));
  auto get_awareness = reinterpret_cast<get_awareness_fn>(
      GetProcAddress(user32, "GetAwarenessFromDpiAwarenessContext"));
  if (get_ctx == nullptr || get_awareness == nullptr) return -1;
  return get_awareness(get_ctx());
}
#endif

}  // namespace

int main() {
  using molink::platform::prepare_process;
  using molink::platform::process_prepared;

  expect(!process_prepared(), "a fresh process is not prepared yet");

  prepare_process();
  expect(process_prepared(), "prepare_process records the request");

#if defined(_WIN32)
  // The console may be absent (ctest captures through pipes); only assert the
  // code page where there is a console to switch.
  if (GetConsoleWindow() != nullptr) {
    expect(GetConsoleOutputCP() == CP_UTF8,
           "console output code page is UTF-8");
    expect(GetConsoleCP() == CP_UTF8, "console input code page is UTF-8");
  }

  const int awareness = thread_dpi_awareness();
  if (awareness >= 0) {
    expect(awareness == kPerMonitorAware,
           "process is per-monitor DPI aware (capture stays in physical px)");
  }
#endif

  // main() runs once today, but the call is documented as repeatable and the
  // desktop shell restarts the core inside the same process on some paths.
  prepare_process();
  expect(process_prepared(), "repeated prepare_process is harmless");
#if defined(_WIN32)
  if (GetConsoleWindow() != nullptr) {
    expect(GetConsoleOutputCP() == CP_UTF8,
           "repeated call leaves the console on UTF-8");
  }
#endif

  std::fprintf(stderr, "process_prepare: %d checks, %d failures\n", g_checks,
               g_failures);
  return g_failures == 0 ? 0 : 1;
}
