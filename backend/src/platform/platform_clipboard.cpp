#include "platform/platform.h"

#include <memory>
#include <string>

#include "clipboard/clipboard.h"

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
  return make_x11_clipboard(error);
#endif
}

}  // namespace molink::platform
