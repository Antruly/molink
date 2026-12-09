// Startup session report: which desktop session this process runs in, which
// capture/input backends that implies, and whether the user needs to be warned.
// The classification itself is pure over three environment values, so all the
// ambiguous combinations are asserted here without a display server.
#include <cstdio>
#include <cstring>
#include <string>

#include "platform/display_session.h"

namespace {

int checks = 0;
int failures = 0;

using molink::display::session_type;
using molink::platform::clipboard_session_note;
using molink::platform::describe_display_session;
using molink::platform::display_session;
using molink::platform::display_session_note;

void expect(bool value, const char* description) {
  ++checks;
  if (value) return;
  ++failures;
  std::fprintf(stderr, "FAIL: %s\n", description);
}

void expect_session(const display_session& session, session_type type,
                    const char* capture, const char* input,
                    const char* what) {
  expect(session.type == type, what);
  expect(session.capture_backend != nullptr &&
             std::strcmp(session.capture_backend, capture) == 0,
         what);
  expect(session.input_backend != nullptr &&
             std::strcmp(session.input_backend, input) == 0,
         what);
}

}  // namespace

int main() {
  // A Wayland session exports DISPLAY for XWayland too; XDG_SESSION_TYPE wins
  // so the portal is chosen rather than the X11 server.
  expect_session(describe_display_session("wayland", "wayland-0", ":0"),
                 session_type::wayland, "portal", "portal",
                 "wayland session with XWayland uses the portal");

  // XDG_SESSION_TYPE=wayland is authoritative even when WAYLAND_DISPLAY is
  // missing (a login session whose socket is not shared with this process).
  expect_session(describe_display_session("Wayland", "", ":0"),
                 session_type::wayland, "portal", "portal",
                 "XDG_SESSION_TYPE=wayland alone selects the portal");

  expect_session(describe_display_session("", "wayland-1", ""),
                 session_type::wayland, "portal", "portal",
                 "WAYLAND_DISPLAY without DISPLAY selects the portal");

  expect_session(describe_display_session("x11", "", ":0"), session_type::x11,
                 "x11", "x11", "explicit x11 session uses the X11 backends");

  expect_session(describe_display_session("", "", ":1"), session_type::x11,
                 "x11", "x11", "DISPLAY alone means an X11 session");

  // Both display variables without XDG_SESSION_TYPE is an X11 client inside
  // XWayland or a Wayland session; refuse to guess.
  expect_session(describe_display_session("", "wayland-0", ":0"),
                 session_type::unknown, "unknown", "unknown",
                 "ambiguous environment stays unknown");

  expect_session(describe_display_session("", "", ""), session_type::unknown,
                 "unknown", "unknown", "empty environment stays unknown");

  expect(display_session_note(session_type::wayland) != nullptr,
         "a wayland session gets a startup note");
  expect(display_session_note(session_type::x11) == nullptr,
         "an x11 session needs no note");
  expect(display_session_note(session_type::unknown) == nullptr,
         "an unknown session needs no note");

  // The note must name the portal, otherwise the user cannot act on it.
  const char* note = display_session_note(session_type::wayland);
  expect(note != nullptr && std::strstr(note, "xdg-desktop-portal") != nullptr,
         "the wayland note names xdg-desktop-portal");
  expect(note != nullptr && std::strstr(note, "XWayland") != nullptr,
         "the wayland note explains the XWayland fallback");

  // The clipboard has its own reach: on Wayland the backend is the X11
  // selection, i.e. the compositor bridge, and saying nothing would let a
  // bridged clipboard pass for a native one.
  expect(clipboard_session_note(session_type::wayland) != nullptr,
         "a wayland session gets a clipboard reach note");
  expect(clipboard_session_note(session_type::x11) == nullptr,
         "an x11 session clipboard needs no note");
  expect(clipboard_session_note(session_type::unknown) == nullptr,
         "an unknown session clipboard needs no note");

  const char* clip = clipboard_session_note(session_type::wayland);
  expect(clip != nullptr && std::strstr(clip, "X11 selection") != nullptr,
         "the clipboard note names the X11 selection");
  expect(clip != nullptr && std::strstr(clip, "XWayland") != nullptr,
         "the clipboard note says XWayland is what provides it");
  // The diagnostics redactor rewrites "session: <word>"; a note that starts
  // that way would lose its first word in the log it exists for.
  expect(clip != nullptr && std::strstr(clip, "session:") == nullptr,
         "the clipboard note avoids the session: redaction shape");

  std::printf("%d checks, %d failures\n", checks, failures);
  return failures == 0 ? 0 : 1;
}
