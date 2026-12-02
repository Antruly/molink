#pragma once

#include <cstdint>

/// Pure geometry and button mapping shared by the Wayland backends and their
/// tests. Nothing here touches D-Bus, PipeWire or X11.
namespace molink::wayland {

/// The protocol numbers pointer buttons the way a browser does (1 left, 2
/// middle, 3 right, 4 back, 5 forward); the Linux input subsystem calls the
/// same physical buttons 272, 274, 273, 275 and 276. Returns 0 for a button
/// the portal has no evdev code for.
inline int evdev_button_code(int protocol_button) {
  switch (protocol_button) {
    case 1:
      return 272;  // BTN_LEFT
    case 2:
      return 274;  // BTN_MIDDLE
    case 3:
      return 273;  // BTN_RIGHT
    case 4:
      return 275;  // BTN_SIDE
    case 5:
      return 276;  // BTN_EXTRA
    default:
      return 0;
  }
}

/// One axis of an absolute pointer position: @p normalized is 0..1 over the
/// stream, @p logical_size is the stream's logical width or height. The result
/// stays inside `[0, logical_size - 1]` so the pointer never lands on a
/// coordinate the compositor would reject.
inline double absolute_axis(double normalized, int logical_size) {
  if (logical_size <= 1) return 0.0;
  if (normalized < 0.0) normalized = 0.0;
  if (normalized > 1.0) normalized = 1.0;
  const double value = normalized * static_cast<double>(logical_size - 1);
  return value < 0.0 ? 0.0 : value;
}

/// The Linux evdev keycode for an X11 keycode. The X server's evdev keymap
/// puts every key at `evdev + 8`; the portal's RemoteDesktop interface takes
/// the evdev number. Returns 0 for a keycode that has no evdev equivalent.
inline uint32_t x11_to_evdev_keycode(uint32_t x11_keycode) {
  return x11_keycode > 8 ? x11_keycode - 8 : 0;
}

}  // namespace molink::wayland
