#pragma once

#include <memory>
#include <string>

namespace molink {

/// Injects pointer and keyboard events into the local display.
///
/// Coordinates are normalized to [0, 1] so the client does not need to know the
/// capture resolution. The interface is transport-agnostic: the WebSocket
/// handler parses JSON and calls these methods.
class input_injector {
 public:
  enum class status { ok, rejected, unavailable };

  virtual ~input_injector() = default;

  virtual bool available() const = 0;
  virtual std::string backend() const = 0;

  /// One sentence a host or monitor needs to explain why injection may reach
  /// nothing, or nullptr when the backend has nothing to add. macOS reports a
  /// missing Accessibility grant here: CGEventPost is dropped silently in that
  /// state, which otherwise reads as a bug in the injection path. Read live,
  /// not cached, so granting or revoking permission shows up without a restart.
  virtual const char* note() const { return nullptr; }

  /// Tells the injector which monitor the remote view shows. Coordinates are
  /// in the platform's input units (desktop pixels on X11/Windows, points on
  /// macOS). The default is the whole screen.
  virtual void set_display_rect(int x, int y, int width, int height) {
    (void)x;
    (void)y;
    (void)width;
    (void)height;
  }

  /// Aligns the host's CapsLock/NumLock with the viewer's keyboard.
  ///
  /// A remote desktop has one keyboard state but two keyboards: the local one
  /// the user is looking at, and the host's. Sending only key codes leaves the
  /// two lock keys free to disagree, so a viewer with CapsLock on types
  /// lowercase on the host, and a viewer with NumLock off still gets keypad
  /// digits because the host's NumLock is on. The viewer reports its state
  /// with the keys it sends; the backend flips the host's lock key when they
  /// disagree and puts the original state back when the session ends.
  ///
  /// Each argument is 1 (on), 0 (off) or -1 (the client did not say, in which
  /// case the backend keeps its old per-key compensation). Backends that have
  /// no such state (macOS keypads always produce digits) ignore the call.
  virtual void set_lock_state(int caps, int num) {
    (void)caps;
    (void)num;
  }

  virtual status move(double nx, double ny) = 0;
  /// Moves the pointer by a step instead of to a position.
  ///
  /// A viewer that holds the pointer captive (pointer lock, the way a 3D
  /// scene or a remote CAD tool wants it) has no absolute position to report:
  /// the pointer stops at the edge of the page and the page only learns how
  /// far the mouse travelled. @p fx and @p fy are that step as a fraction of
  /// the displayed picture, so the host scales it by the display it captures
  /// (`scale_relative`, `input/display_rect.h`).
  ///
  /// The default is `unavailable`, because absolute positioning is the only
  /// thing every backend can do: the Wayland portal RemoteDesktop interface
  /// only offers absolute motion, and saying "unavailable" makes the host
  /// answer `input_unavailable` instead of quietly dropping the movement.
  /// @see relative_motion()
  virtual status move_relative(double fx, double fy) {
    (void)fx;
    (void)fy;
    return status::unavailable;
  }

  /// Whether this backend implements move_relative(). The welcome reports it
  /// as `input_relative`, so a viewer can hide the capture toggle on a host
  /// that could only ever refuse it.
  virtual bool relative_motion() const { return false; }

  virtual status button(int button, bool down) = 0;
  /// dx/dy in wheel notches; positive y scrolls down.
  virtual status wheel(int dx, int dy) = 0;
  /// @p code is a browser KeyboardEvent.code ("KeyA", "Enter", "ArrowLeft").
  virtual status key(const std::string& code, bool down) = 0;
  /// Types composed/IME text as Unicode. Used by the mobile virtual keyboard
  /// where key codes are not available.
  virtual status text(const std::string& utf8) = 0;

  /// Releases anything held down, so a client disconnect cannot leave the
  /// remote machine with a stuck modifier or button.
  virtual void release_all() = 0;
};

/// Returns nullptr when the build has no X11 support or the X server lacks
/// XTEST. Never throws.
std::unique_ptr<input_injector> make_x11_input(std::string& err);

/// Wayland input through the xdg-desktop-portal RemoteDesktop interface.
/// Returns nullptr when the build lacks portal support or the user denied the
/// remote-control request.
std::unique_ptr<input_injector> make_wayland_input(std::string& err);

/// Windows SendInput backend. Returns nullptr on other platforms.
std::unique_ptr<input_injector> make_windows_input(std::string& err);

/// macOS CGEvent backend. Returns nullptr on other platforms.
std::unique_ptr<input_injector> make_macos_input(std::string& err);

}  // namespace molink
