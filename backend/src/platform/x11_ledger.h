#ifndef MOLINK_PLATFORM_X11_LEDGER_H
#define MOLINK_PLATFORM_X11_LEDGER_H

// Which X11 connections this process holds, written into the crash report.
//
// The core keeps four connections at once (capture, clipboard, input, the
// Wayland portal's parent window) on threads that all run at the same time.
// When libX11 loses track of the request sequence on one of them the process
// dies inside `XPending` with
//
//   [xcb] Unknown sequence number while processing queue
//   molink-core: xcb_io.c:287: poll_for_event: Assertion
//                `!xcb_xlib_threads_sequence_lost' failed.
//
// and the backtrace names `XPending` but not *which* connection, nor whether
// the connection was read on the thread that opened it. The failure is a race:
// it reproduces on a loaded 2-vCPU CI runner and not on an idle desktop, so
// the report has to carry the state instead of the developer reproducing it.
//
// Every `XOpenDisplay` in the core registers here. The fatal-signal handler
// appends one `x11.connection` line per live connection --
//
//   x11.connection label=capture fd=12 opener=8201 queued=2 own=1
//
// `own=1` marks the connection opened by the thread that is crashing, and
// `queued` is `XEventsQueued(.., QueuedAlready)`, libX11's own count of events
// waiting on it. A crash in `XPending` with `own=1` says this connection's
// queue was being drained by its owner; `own=0` says another thread reached
// into a connection it does not own; two live lines with the same fd say a
// closed connection's descriptor was handed out again. Those are different
// bugs and the line tells them apart.
//
// Registration happens once per connection, under a mutex. The report is read
// only from the signal handler and takes no locks: entries change only when a
// connection is opened or closed, and the process is already dying.

#include <cstddef>
#include <mutex>

#if MOLINK_HAVE_X11
#include <sys/syscall.h>
#include <unistd.h>

#include <X11/Xlib.h>
#endif

#include "diag_log.h"
#include "platform/crash_backend.h"

namespace molink::platform {

#if MOLINK_HAVE_X11

namespace detail {

constexpr int kMaxX11Connections = 8;

struct x11_connection {
  /// Static string owned by the caller ("capture", "clipboard", ...).
  const char* label = nullptr;
  Display* display = nullptr;
  int fd = -1;
  /// Kernel thread id of the thread that opened the display.
  long opener = 0;
  bool live = false;
};

inline x11_connection* x11_connections() {
  static x11_connection slots[kMaxX11Connections] = {};
  return slots;
}

inline std::mutex& x11_connections_mutex() {
  static std::mutex mutex;
  return mutex;
}

inline long current_thread_id() {
  return static_cast<long>(::syscall(SYS_gettid));
}

// The formatters below exist because the report is written from a signal
// handler, where snprintf and std::string are not safe.

inline void ledger_append(char*& cursor, char* end, const char* text) {
  while (*text != '\0' && cursor < end) *cursor++ = *text++;
}

inline void ledger_number(char*& cursor, char* end, long long value) {
  const bool negative = value < 0;
  unsigned long long magnitude =
      negative ? static_cast<unsigned long long>(-(value + 1)) + 1ull
               : static_cast<unsigned long long>(value);
  char digits[24] = {};
  int count = 0;
  do {
    digits[count++] = static_cast<char>('0' + magnitude % 10);
    magnitude /= 10;
  } while (magnitude != 0);
  if (negative && cursor < end) *cursor++ = '-';
  while (count > 0 && cursor < end) *cursor++ = digits[--count];
}

inline void x11_write_report(int fd) {
  x11_connection* slots = x11_connections();
  const long me = current_thread_id();
  char line[224] = {};
  for (int i = 0; i < kMaxX11Connections; ++i) {
    const x11_connection& connection = slots[i];
    Display* display = connection.display;
    if (!connection.live || display == nullptr) continue;
    // XEventsQueued/QueuedAlready is a plain look at the connection's queue:
    // no request goes out, which matters while the process is crashed.
    const int queued = XEventsQueued(display, QueuedAlready);
    char* cursor = line;
    char* end = line + sizeof(line) - 1;
    ledger_append(cursor, end, "x11.connection label=");
    ledger_append(cursor, end,
                  connection.label != nullptr ? connection.label : "?");
    ledger_append(cursor, end, " fd=");
    ledger_number(cursor, end, connection.fd);
    ledger_append(cursor, end, " opener=");
    ledger_number(cursor, end, connection.opener);
    ledger_append(cursor, end, " queued=");
    ledger_number(cursor, end, queued);
    ledger_append(cursor, end, " own=");
    ledger_number(cursor, end, connection.opener == me ? 1 : 0);
    if (cursor < end) *cursor++ = '\n';
    const std::size_t length = static_cast<std::size_t>(cursor - line);
    std::size_t written = 0;
    while (written < length) {
      const ssize_t n = ::write(fd, line + written, length - written);
      if (n <= 0) break;
      written += static_cast<std::size_t>(n);
    }
  }
}

}  // namespace detail

/// Hooks the ledger into the crash report. Idempotent; `x11_note_display`
/// calls it, so a crash anywhere after the first connection carries the table.
inline void x11_install_ledger() {
  static std::once_flag once;
  std::call_once(once, [] {
    crash_backend::set_crash_section(&detail::x11_write_report);
  });
}

/// Records a freshly opened X11 connection and the thread that owns it. Call
/// right after a successful `XOpenDisplay`, before the first request goes out.
inline void x11_note_display(const char* label, Display* display) {
  if (display == nullptr) return;
  x11_install_ledger();
  const int fd = ConnectionNumber(display);
  const long tid = detail::current_thread_id();
  {
    std::lock_guard<std::mutex> lock(detail::x11_connections_mutex());
    detail::x11_connection* slots = detail::x11_connections();
    detail::x11_connection* slot = nullptr;
    for (int i = 0; i < detail::kMaxX11Connections; ++i) {
      if (!slots[i].live) {
        slot = &slots[i];
        break;
      }
    }
    if (slot == nullptr) return;  // eight connections is already a bug
    slot->label = label;
    slot->display = display;
    slot->fd = fd;
    slot->opener = tid;
    slot->live = true;
  }
  // One line per connection: the fds are what a later crash dump's fd reuse
  // is read against, and the line belongs on the normal session timeline.
  diag().log(diag_level::info, "x11.display", std::string(),
             {{"label", label},
              {"fd", std::to_string(fd)},
              {"tid", std::to_string(tid)}});
}

/// Clears the entry before the display is closed, so a dump never resolves an
/// fd the kernel already handed out again.
inline void x11_forget_display(Display* display) {
  if (display == nullptr) return;
  std::lock_guard<std::mutex> lock(detail::x11_connections_mutex());
  detail::x11_connection* slots = detail::x11_connections();
  for (int i = 0; i < detail::kMaxX11Connections; ++i) {
    if (slots[i].live && slots[i].display == display) {
      slots[i].live = false;
      slots[i].display = nullptr;
      diag().log(diag_level::info, "x11.display.close", std::string(),
                 {{"label", slots[i].label != nullptr ? slots[i].label : "?"},
                  {"fd", std::to_string(slots[i].fd)}});
      return;
    }
  }
}

#endif  // MOLINK_HAVE_X11

}  // namespace molink::platform

#endif  // MOLINK_PLATFORM_X11_LEDGER_H
