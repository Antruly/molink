// Windows half of the console hang-up contract: SetConsoleCtrlHandler.
//
// Ctrl-C / Ctrl-Break are reported as keep_running so the core shuts down
// through its own loop (the session has to release capture and transports).
// Close / logoff / shutdown get FALSE back: Windows terminates the process
// right after the handler returns, so the callback writes its app.exit line
// synchronously and then lets the default handler run.

#if defined(_WIN32)

#include "platform/console_exit.h"

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>

namespace molink::platform {
namespace {

console_exit_callback g_on_event = nullptr;

BOOL WINAPI on_console_ctrl(DWORD type) {
  if (g_on_event == nullptr) return FALSE;
  console_exit_event event;
  event.code = static_cast<int>(type);
  switch (type) {
    case CTRL_C_EVENT:
    case CTRL_BREAK_EVENT:
      event.reason = "console-interrupt";
      event.keep_running = true;
      g_on_event(event);
      return TRUE;
    case CTRL_CLOSE_EVENT:
      event.reason = "console-close";
      break;
    case CTRL_LOGOFF_EVENT:
      event.reason = "console-logoff";
      break;
    case CTRL_SHUTDOWN_EVENT:
      event.reason = "console-shutdown";
      break;
    default:
      break;
  }
  g_on_event(event);
  return FALSE;
}

}  // namespace

bool install_console_exit_guard(console_exit_callback on_event) {
  if (on_event == nullptr) return false;
  g_on_event = on_event;
  return SetConsoleCtrlHandler(on_console_ctrl, TRUE) != 0;
}

}  // namespace molink::platform

#endif  // _WIN32
