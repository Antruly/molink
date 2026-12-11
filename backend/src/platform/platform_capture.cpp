#include "platform/platform.h"

#include <cstdio>
#include <cstdlib>
#include <memory>
#include <string>
#include <utility>

#include "capture/capture.h"

#if defined(_WIN32)
#include "capture/windows_secure_capture.h"
#include "service_control.h"
#endif

#if !defined(_WIN32) && !defined(__APPLE__) && MOLINK_HAVE_WAYLAND
#include "display/session_type.h"
#endif

namespace molink::platform {
namespace {

/// True when this process is running inside a Wayland session.
///
/// X11 (XWayland) only sees XWayland clients, while the portal captures the
/// whole composited desktop, so the session type decides which backend is
/// tried first. Read from the environment here rather than passed down so
/// every caller gets the same rule.
bool wayland_session_active() {
#if !defined(_WIN32) && !defined(__APPLE__) && MOLINK_HAVE_WAYLAND
  const auto env = [](const char* name) {
    const char* value = std::getenv(name);
    return value != nullptr ? std::string(value) : std::string();
  };
  return display::detect_session_type(env("XDG_SESSION_TYPE"),
                                      env("WAYLAND_DISPLAY"),
                                      env("DISPLAY")) ==
         display::session_type::wayland;
#else
  return false;
#endif
}

}  // namespace

std::shared_ptr<capture_source> make_capture(const capture_options& options,
                                             bool allow_display,
                                             std::string& note) {
  if (allow_display) {
#if defined(_WIN32)
    // When the session service is installed it launches a SYSTEM helper in the
    // active console session; that helper is the only source that can see the
    // Winlogon desktop. On a normal Default desktop its GDI capture is slower
    // and misses DWM-composited regions (stale wallpaper blocks), so prefer
    // DXGI there and keep the helper only for the lock/login screen.
    if (query_session_service().installed && running_in_console_session()) {
      std::unique_ptr<capture_source> secure =
          make_windows_secure_capture(options);
      if (secure) {
        std::string secure_error;
        if (secure->start(secure_error)) {
          if (secure->is_secure_desktop()) {
            note = "secure-desktop";
            return secure;
          }
          secure->stop();
        }
      }
    }
    std::unique_ptr<capture_source> windows = make_windows_capture(options);
    if (windows) {
      std::string err;
      if (windows->start(err)) {
        note = windows->backend();
        return windows;
      }
      note = "windows capture unavailable: " + err;
    }
    // Windows 7 predates DXGI Desktop Duplication; BitBlt still captures the
    // composited desktop there.
    std::unique_ptr<capture_source> gdi = make_windows_gdi_capture(options);
    if (gdi) {
      std::string err;
      if (gdi->start(err)) {
        note = gdi->backend();
        return gdi;
      }
      note += note.empty() ? "gdi capture unavailable: " + err
                           : "; gdi capture unavailable: " + err;
    }
    if (!note.empty()) note += "; using synthetic frames";
#elif defined(__APPLE__)
    std::unique_ptr<capture_source> macos = make_macos_capture(options);
    if (macos) {
      std::string err;
      if (macos->start(err)) {
        note = macos->backend();
        return macos;
      }
      note = "macos capture unavailable: " + err + "; using synthetic frames";
    }
#else
    if (wayland_session_active()) {
      std::unique_ptr<capture_source> wayland = make_wayland_capture(options);
      if (wayland) {
        std::string err;
        if (wayland->start(err)) {
          note = wayland->backend();
          return wayland;
        }
        note = "wayland capture unavailable: " + err +
               "; falling back to XWayland";
        std::fprintf(stderr, "molink capture: %s\n", note.c_str());
      }
    }
#if MOLINK_HAVE_X11
    std::unique_ptr<capture_source> x11 = make_x11_capture(options);
    if (x11) {
      std::string err;
      if (x11->start(err)) {
        // Keep why the Wayland attempt failed. Overwriting the note with the
        // X11 backend made a host that never got the portal grant look
        // identical to one that chose XWayland: the ready summary and the
        // support log then had no way to tell them apart.
        note = note.empty() ? x11->backend()
                            : x11->backend() + " (" + note + ")";
        return x11;
      }
      note = (note.empty() ? "" : note + "; ") +
             "x11 capture unavailable: " + err;
    }
#endif
    if (!note.empty()) note += "; using synthetic frames";
    else note = "built without a display capture backend; using synthetic frames";
#endif
  } else {
    note = "capture disabled by configuration; using synthetic frames";
  }

  std::unique_ptr<capture_source> synthetic = make_synthetic_capture(options);
  std::string err;
  if (!synthetic->start(err)) {
    note = "synthetic capture failed: " + err;
    return nullptr;
  }
  if (note.empty()) note = "synthetic";
  return synthetic;
}

}  // namespace molink::platform
