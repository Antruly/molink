#include "platform/platform.h"

#include <memory>
#include <string>

#include "clipboard/clipboard.h"
#include "platform/display_session.h"

namespace molink::platform {

std::unique_ptr<clipboard_service> make_clipboard(std::string& error) {
#if defined(_WIN32)
  return make_windows_clipboard(error);
#elif defined(__APPLE__)
  return make_macos_clipboard(error);
#else
  // X11 selection, which also reaches Wayland-native copies: the compositor
  // mirrors the Wayland clipboard into XWayland, so a GNOME/Wayland session
  // serves text, images and file lists through the same backend. A native
  // portal backend, when it exists, is added here and tried first.
  std::unique_ptr<clipboard_service> service = make_x11_clipboard(error);
  if (!service) {
    // Inside a Wayland session the X11 selection only exists when the
    // compositor runs XWayland, and there is no native Wayland clipboard
    // backend yet. Name that instead of leaving the user with an Xlib error:
    // "clipboard: none" with no reason is exactly what makes the feature look
    // broken rather than absent.
    const auto session = current_display_session();
    if (session && session->type == display::session_type::wayland) {
      error = "no clipboard sync on this Wayland session (no native Wayland "
              "clipboard backend yet; the X11 selection needs XWayland): " +
              error;
    }
  }
  return service;
#endif
}

}  // namespace molink::platform
