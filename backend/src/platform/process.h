#pragma once

/// Process-wide preparation that every host mode needs before it touches the
/// console, the desktop coordinates or the CRT's narrow-string functions.
///
/// This is OS glue, not host logic, so it lives in the platform layer: the
/// entry point asks for it once and no longer carries the Win32 calls itself.
namespace molink::platform {

/// Prepare the process for host work. Safe to call more than once; the second
/// call repeats the same idempotent OS requests and changes nothing.
///
/// Windows: select UTF-8 for the CRT and the console (a Chinese Windows would
/// otherwise print its verification code as mojibake), then declare
/// per-monitor DPI awareness so GetSystemMetrics / BitBlt / SendInput keep
/// working in physical pixels instead of the virtualized system-DPI grid.
///
/// POSIX: no-op. The locale comes from the environment and there is no DPI
/// virtualisation, so there is nothing to request.
void prepare_process();

/// True once prepare_process() has run. Read by diagnostics and tests; it
/// reports the request, not the OS's answer.
bool process_prepared();

}  // namespace molink::platform
