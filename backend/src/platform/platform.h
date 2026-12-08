#pragma once

#include <functional>
#include <memory>
#include <string>

namespace molink {
class audio_source;
class clipboard_service;
class capture_source;
class input_injector;
class voice_engine;
struct capture_options;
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

/// Clipboard backend for this OS: Win32, NSPasteboard or the X11 selection
/// (which also carries Wayland-native copies through the compositor's
/// bridge). Returns nullptr with @p error set when no backend can start; the
/// caller keeps running without clipboard sync rather than failing the host.
std::unique_ptr<clipboard_service> make_clipboard(std::string& error);

/// Frame source for this OS, with the per-platform fallback order
/// (Windows: secure desktop -> DXGI -> BitBlt; macOS: ScreenCaptureKit;
/// Linux: portal/PipeWire when the session is Wayland, then XShm), ending on
/// synthetic frames when no display source can be started.
/// @p allow_display false forces the synthetic source (tests, --no-capture).
/// @p note always receives a human-readable description for logs and /api/info.
std::shared_ptr<capture_source> make_capture(const capture_options& options,
                                             bool allow_display,
                                             std::string& note);

/// System audio loopback for this OS: WASAPI render loopback on Windows and the
/// default sink monitor on Linux (PulseAudio/PipeWire). Returns nullptr with
/// @p error set when the platform has no capture backend or no output device;
/// the host then advertises no audio instead of failing to start.
std::unique_ptr<audio_source> make_audio(std::string& error);

/// Two-way call audio for this OS. Only Windows has a backend (WASAPI capture
/// and render); elsewhere this returns nullptr with @p error set so calls stay
/// listen-only rather than failing.
std::unique_ptr<voice_engine> make_voice(std::string& error);

/// Human-readable identifier of the platform layer ("windows", "macos",
/// "linux"), used in diagnostics.
const char* name();

}  // namespace molink::platform
