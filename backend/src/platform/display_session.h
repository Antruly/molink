#pragma once

#include <optional>
#include <string>

#include "display/session_type.h"

namespace molink::platform {

/// What this process can say about the desktop it runs in.
///
/// Linux tells native X11 from Wayland, and that choice decides the capture and
/// input backends: a Wayland session goes through xdg-desktop-portal, everything
/// else through X11. Windows and macOS have no such split (there is exactly one
/// backend pair), so current_display_session() answers nullopt there and the
/// caller stays silent instead of logging a meaningless "unknown".
struct display_session {
  display::session_type type = display::session_type::unknown;
  const char* capture_backend = "unknown";
  const char* input_backend = "unknown";
};

/// Classify a session from the environment values that separate native X11
/// from Wayland and its XWayland bridge. An empty string means "not set".
/// Pure, so every combination is testable without a display server.
display_session describe_display_session(const std::string& xdg_session_type,
                                         const std::string& wayland_display,
                                         const std::string& display);

/// describe_display_session() over this process's environment. Empty on the
/// platforms whose session kind is not observable this way.
std::optional<display_session> current_display_session();

/// Startup explanation for @p type, or nullptr when the session needs none.
/// Only Wayland needs one: capture and input then go through
/// xdg-desktop-portal, and a denied dialog silently leaves XWayland only.
const char* display_session_note(display::session_type type);

}  // namespace molink::platform
