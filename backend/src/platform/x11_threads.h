#ifndef MOLINK_PLATFORM_X11_THREADS_H
#define MOLINK_PLATFORM_X11_THREADS_H

// One definition of "libX11 is safe to use from several threads here".
//
// Xlib keeps its request queues unlocked until `XInitThreads()` has run, and
// the call only takes effect before the first display is opened. The core
// holds several X11 connections at once -- capture (Damage pump on its own
// thread), clipboard (selection loop on its own thread), input (XTest from the
// session threads) and the Wayland portal's parent window -- and opens them
// from different threads while the others are already busy. Without this call
// any overlap writes into libX11's unlocked queues and the process dies with
// SIGABRT inside `__assert_fail`, e.g.
//
//   signal=6 SIGABRT
//   libc __assert_fail
//   libX11 _XEventsQueued / XPending
//   molink-core (capture thread)
//
// That is exactly what the video acceptance row hit: the host played a film and
// synced the clipboard, aborted after ~3 s inside `XPending`, the viewer never
// got another picture, and the job reported "the picture stopped arriving"
// without naming the crash. The same abort ends any session, so every X11 entry
// point calls this before opening its display.

#include <atomic>

#if MOLINK_HAVE_X11
#include <X11/Xlib.h>
#endif

#include "diag_log.h"

namespace molink::platform {

namespace detail {
inline std::atomic<bool>& x11_threads_state() {
  static std::atomic<bool> ready{false};
  return ready;
}
}  // namespace detail

/// Enables Xlib's per-connection locking. Call before `XOpenDisplay()`.
///
/// Idempotent and safe to call concurrently: the first caller runs
/// `XInitThreads()` and the rest see the result. A no-op on builds without X11.
inline void x11_init_threads() {
#if MOLINK_HAVE_X11
  bool expected = false;
  if (detail::x11_threads_state().compare_exchange_strong(expected, true)) {
    XInitThreads();
    // One line per process, before the first display exists: later crash
    // reports can be read against "Xlib was locked" instead of guessed at.
    diag().log(diag_level::info, "x11.threads", std::string(),
               {{"xlib", "per-connection-locking"}, {"order", "before-first-display"}});
  }
#endif
}

/// True once `x11_init_threads()` has run, so startup diagnostics can say
/// whether this process locked Xlib before its first connection.
inline bool x11_threads_ready() { return detail::x11_threads_state().load(); }

}  // namespace molink::platform

#endif  // MOLINK_PLATFORM_X11_THREADS_H
