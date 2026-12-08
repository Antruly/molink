// POSIX half of the console hang-up contract: a terminal that goes away
// delivers SIGHUP to the foreground process group. Until now nothing caught it,
// so a core started from a terminal that was then closed died without an
// app.exit line in its diagnostic file. SIGINT/SIGTERM stay in main(): they are
// deliberate stop requests, not a vanished console.

#if !defined(_WIN32)

#include "platform/console_exit.h"

#include <csignal>

namespace molink::platform {
namespace {

console_exit_callback g_on_event = nullptr;

extern "C" void on_hangup(int signal_number) {
  if (g_on_event == nullptr) return;
  console_exit_event event;
  event.reason = "console-close";
  event.code = signal_number;
  event.keep_running = true;
  g_on_event(event);
}

}  // namespace

bool install_console_exit_guard(console_exit_callback on_event) {
  if (on_event == nullptr) return false;
  g_on_event = on_event;
  struct sigaction action {};
  action.sa_handler = on_hangup;
  sigemptyset(&action.sa_mask);
  action.sa_flags = 0;
  return sigaction(SIGHUP, &action, nullptr) == 0;
}

}  // namespace molink::platform

#endif  // !_WIN32
