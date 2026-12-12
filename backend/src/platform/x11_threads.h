#ifndef MOLINK_PLATFORM_X11_THREADS_H
#define MOLINK_PLATFORM_X11_THREADS_H

// One definition of "libX11 is safe to use from several threads here".
//
// Xlib only locks its connections after `XInitThreads()` has run, and the call
// is only effective before the first display is opened. The core keeps three
// X11 connections alive at once -- capture (Damage pump), clipboard (selection
// poll) and input (XTest) -- and each lives on its own thread. Without this
// call every thread writes into libX11's unlocked request queues; while one
// connection is mid-request another thread's Xlib call trips libxcb's
// `!xcb_xlib_unknown_req_in_deq` assertion and the process dies with SIGABRT.
//
// That is what the video acceptance row hit: a host playing a film and syncing
// the clipboard aborted after ~4 s inside `x11_capture::thread_main`'s
// `XPending`, the viewer never got another picture, and the CI job reported
// "the picture stopped arriving" without naming the crash. The same abort can
// end any session, so every X11 entry point calls this before opening.

#include <mutex>

#if MOLINK_HAVE_X11
#include <X11/Xlib.h>
#endif

namespace molink::platform {

/// Enables Xlib's per-connection locking. Call before `XOpenDisplay()`.
///
/// Idempotent: `std::call_once` makes a second service starting later cheap,
/// and it keeps two entry points that initialise concurrently from racing.
inline void x11_init_threads() {
#if MOLINK_HAVE_X11
  static std::once_flag once;
  std::call_once(once, [] { XInitThreads(); });
#endif
}

}  // namespace molink::platform

#endif  // MOLINK_PLATFORM_X11_THREADS_H
