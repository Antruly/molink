#pragma once

// Contract between main() and the OS "the console is going away" events. The
// core is usually started by the desktop shell with a console of its own; when
// that console disappears (window closed, user logged off, machine shutting
// down) the OS terminates the process, and one app.exit line has to reach the
// diagnostic file before that happens.
//
// Windows raises console control events on a dedicated thread; POSIX delivers
// SIGHUP when the controlling terminal disappears. SIGINT/SIGTERM stay with the
// caller: they mean "stop", not "the console is gone".

namespace molink::platform {

struct console_exit_event {
  /// console-interrupt / console-close / console-logoff / console-shutdown.
  const char* reason = "console";
  /// Raw OS event or signal number, for the diagnostic line.
  int code = 0;
  /// True when the process keeps running after the handler returns (Ctrl-C /
  /// Ctrl-Break on Windows, SIGHUP on POSIX); false when the OS terminates it
  /// as soon as the handler is done (console close, logoff, shutdown).
  bool keep_running = false;
};

/// Runs on the console control thread or inside a signal handler, so it may
/// only touch atomics: no allocation, logging or locking.
using console_exit_callback = void (*)(const console_exit_event& event);

/// Installs the console hang-up handler. Returns false, installing nothing,
/// when @p on_event is null or the OS call fails.
bool install_console_exit_guard(console_exit_callback on_event);

}  // namespace molink::platform
