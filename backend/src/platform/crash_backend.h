#pragma once

#include <string>

namespace molink::platform::crash_backend {

/// Platform half of crash_dump.h. Exactly one of
/// platform/crash_dump_windows.cpp and platform/crash_dump_posix.cpp defines
/// these, so the caller never needs a platform branch.
///
/// @p diag_file, when non-empty, also receives one
/// `app.crash signal=.. addr=.. dump=..` line, opened from the handler with a
/// plain append write (never through diag(), which uses mutexes).
void install(const std::string& config_dir, const std::string& diag_file);

/// Point the handler's `app.crash` line at today's diagnostic file. Called at
/// startup and once per day by the maintenance thread; an empty path disables
/// that line. Safe to call while other threads run.
void set_diag_file(const std::string& path);

/// Registers one extra section for the crash report, e.g. the X11 connection
/// table. The writer runs inside the fatal-signal handler: it may only read
/// preallocated state and use async-signal-safe calls (write/close/_exit), and
/// it receives the already-open dump fd. Only the POSIX backend calls it;
/// Windows keeps its Minidump and ignores the registration.
using crash_section_writer = void (*)(int fd);
void set_crash_section(crash_section_writer writer);

}  // namespace molink::platform::crash_backend
