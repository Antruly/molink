#include "platform/platform.h"

#include <cstdio>
#include <functional>
#include <memory>
#include <string>

#include "input/input.h"
#include "platform/adaptive_input.h"
#include "platform/paths.h"

#if defined(_WIN32)
#include "input/windows_secure_input.h"
#endif

namespace molink::platform {

const char* name() { return os_name(host_os()); }

std::unique_ptr<input_injector> make_input(
    const std::function<bool()>& secure_desktop, bool wayland_capture,
    std::string& error) {
#if !defined(_WIN32) && !defined(__APPLE__)
  (void)wayland_capture;
#endif
#if defined(_WIN32)
  std::unique_ptr<input_injector> direct = make_windows_input(error);
  std::unique_ptr<input_injector> secure = make_windows_secure_input();
  if (direct && secure) {
    // The capture backend switches to "secure-desktop" while the console is
    // locked or a UAC prompt is up; input must switch with it.
    return std::make_unique<adaptive_input>(std::move(direct),
                                            std::move(secure), secure_desktop);
  }
  if (direct) return direct;
  return secure;
#elif defined(__APPLE__)
  return make_macos_input(error);
#else
  std::unique_ptr<input_injector> created;
#if MOLINK_HAVE_WAYLAND
  // The portal injector shares the screen-cast session the capture opened,
  // so it is only used when capture really came from the portal. Otherwise
  // XWayland (XTEST) is the correct target: that is what the picture shows.
  if (wayland_capture) {
    created = make_wayland_input(error);
  }
#endif
  if (!created) created = make_x11_input(error);
  return created;
#endif
}

}  // namespace molink::platform
