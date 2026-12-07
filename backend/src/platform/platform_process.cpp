#include "platform/process.h"

#include <atomic>
#include <clocale>

#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#endif

namespace molink::platform {
namespace {

std::atomic<bool> g_prepared{false};

#if defined(_WIN32)

/// Keep GetSystemMetrics/BitBlt/SendInput in physical pixels. System DPI
/// awareness (SetProcessDPIAware) is virtualized on a per-monitor scaling
/// different from the system DPI: a 1920x1080 screen at 112.5% then reports
/// and captures 1707x960 logical pixels. Prefer per-monitor v2, fall back to
/// per-monitor, then to the Windows 7 system-DPI API. Every step is resolved
/// at run time, so one binary still starts on Windows 7.
void apply_dpi_awareness() {
  using set_dpi_ctx_fn = BOOL(WINAPI*)(void*);
  using set_dpi_awareness_fn = HRESULT(WINAPI*)(int);
  bool dpi_ok = false;
  if (HMODULE user32 = GetModuleHandleW(L"user32.dll")) {
    auto set_ctx = reinterpret_cast<set_dpi_ctx_fn>(
        GetProcAddress(user32, "SetProcessDpiAwarenessContext"));
    if (set_ctx != nullptr) {
      // PER_MONITOR_AWARE_V2 = -4
      dpi_ok = set_ctx(reinterpret_cast<void*>(-4)) != FALSE;
    }
  }
  if (!dpi_ok) {
    // shcore.dll is not loaded into every process; load it explicitly so the
    // per-monitor fallback also works on Windows 8.1.
    if (HMODULE shcore = LoadLibraryW(L"shcore.dll")) {
      auto set_awareness = reinterpret_cast<set_dpi_awareness_fn>(
          GetProcAddress(shcore, "SetProcessDpiAwareness"));
      if (set_awareness != nullptr) {
        // PROCESS_PER_MONITOR_DPI_AWARE = 2
        dpi_ok = SUCCEEDED(set_awareness(2));
      }
    }
  }
  if (!dpi_ok) SetProcessDPIAware();
}

/// The manifest already selects UTF-8 as the ANSI code page on Windows 10+;
/// this also covers the C runtime's narrow functions where the OS honours it.
/// Failure is harmless (older Windows keeps its code page).
void apply_console_encoding() {
  std::setlocale(LC_ALL, ".UTF-8");
  // The console itself stays on the OEM code page (936 on a Chinese Windows),
  // which turns every UTF-8 line into mojibake -- including the verification
  // code in the startup summary, the one line needed to connect. Switch both
  // directions to UTF-8; a failure only leaves the previous code page.
  SetConsoleOutputCP(CP_UTF8);
  SetConsoleCP(CP_UTF8);
}

#endif

}  // namespace

void prepare_process() {
  g_prepared.store(true);
#if defined(_WIN32)
  apply_console_encoding();
  apply_dpi_awareness();
#endif
}

bool process_prepared() { return g_prepared.load(); }

}  // namespace molink::platform
