#pragma once

#include <functional>
#include <memory>
#include <string>

namespace molink {
class clipboard_service;
class input_injector;
}  // namespace molink

/// Everything a platform contributes to a host session, built in one place so
/// the rest of the core no longer needs #ifdef to know which OS it runs on.
namespace molink::platform {

/// Pick the input injector that matches the capture backend on this OS.
///
/// Windows pairs SendInput with the SYSTEM helper pipe and switches between
/// them as the console locks or a UAC prompt appears; macOS uses CGEvent;
/// Linux prefers the portal injector when the picture really came from the
/// portal and falls back to XTest.
/// @p secure_desktop reports whether the desktop on screen is the lock/UAC
/// desktop; Windows uses it to route between SendInput and the SYSTEM helper.
std::unique_ptr<input_injector> make_input(
    const std::function<bool()>& secure_desktop, bool wayland_capture,
    std::string& error);

/// Clipboard backend for this OS: Win32, NSPasteboard or X11.
std::unique_ptr<clipboard_service> make_clipboard(std::string& error);

/// Human-readable identifier of the platform layer ("windows", "macos",
/// "linux"), used in diagnostics.
const char* name();

}  // namespace molink::platform
