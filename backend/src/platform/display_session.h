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

/// What the clipboard backend really reaches in @p type, or nullptr when the
/// answer adds nothing (plain X11, Windows, macOS).
///
/// Linux only has the X11 selection backend. Inside a Wayland session that
/// selection is the compositor's XWayland bridge, not the native clipboard, so
/// the reach is "whatever the compositor mirrors in either direction" and a
/// compositor started without XWayland has none at all. The value is reported
/// at startup and in `/healthz` so a user, a monitor and the diagnostics log
/// all see the same words instead of assuming a Windows-grade clipboard.
const char* clipboard_session_note(display::session_type type);

}  // namespace molink::platform
