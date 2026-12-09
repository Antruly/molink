#include "platform/display_session.h"

#include <cstdlib>

namespace molink::platform {
namespace {

/// Backend that capture and input will pick for a session kind. The portal is
/// the only source that sees the whole composited Wayland desktop; X11 uses its
/// own server-side capture and XTest injection.
const char* backend_for(display::session_type type) {
  switch (type) {
    case display::session_type::wayland:
      return "portal";
    case display::session_type::x11:
      return "x11";
    case display::session_type::unknown:
      break;
  }
  return "unknown";
}

}  // namespace

display_session describe_display_session(const std::string& xdg_session_type,
                                         const std::string& wayland_display,
                                         const std::string& display) {
  display_session session;
  session.type = display::detect_session_type(xdg_session_type, wayland_display,
                                              display);
  session.capture_backend = backend_for(session.type);
  session.input_backend = session.capture_backend;
  return session;
}

std::optional<display_session> current_display_session() {
#if defined(__linux__)
  const auto env = [](const char* name) {
    const char* value = std::getenv(name);
    return value != nullptr ? std::string(value) : std::string();
  };
  return describe_display_session(env("XDG_SESSION_TYPE"),
                                  env("WAYLAND_DISPLAY"), env("DISPLAY"));
#else
  return std::nullopt;
#endif
}

const char* display_session_note(display::session_type type) {
  if (type != display::session_type::wayland) return nullptr;
  // No "session:" before a word here: the log redactor turns that shape into
  // "session=***", which would hide the portal name the note exists to give.
  return "Wayland session uses xdg-desktop-portal for capture and input. The "
         "first start asks for screen sharing and remote control; if the "
         "dialog is denied, moLink falls back to XWayland applications.";
}

const char* clipboard_session_note(display::session_type type) {
  if (type != display::session_type::wayland) return nullptr;
  // Same rule as above: no "session:" before a word, the log redactor turns
  // that shape into "session=***" and would eat the first word of the note.
  return "Wayland sessions use the X11 selection, which the compositor "
         "mirrors from its own clipboard. Native Wayland applications are "
         "reached while that bridge runs; a compositor started without "
         "XWayland has no clipboard sync at all.";
}

}  // namespace molink::platform
