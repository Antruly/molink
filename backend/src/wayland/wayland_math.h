#pragma once

#include <cstdint>

/// Pure geometry and button mapping shared by the Wayland backends and their
/// tests. Nothing here touches D-Bus, PipeWire or X11.
namespace molink::wayland {

/// One pixel in the byte order every encoder expects: blue, green, red, alpha.
struct bgra_pixel {
  uint8_t b;
  uint8_t g;
  uint8_t r;
  uint8_t a;
};

/// Normalise one 32-bit source pixel to BGRA.
///
/// @p rgb_order is true when slot 0 is red (`RGBx`/`RGBA` from the
/// compositor); false when it is blue (`BGRx`/`BGRA`). The previous version
/// named the slots by their position instead of their meaning and swapped
/// every non-alpha source, so a red window reached the viewer as blue.
inline bgra_pixel to_bgra(uint8_t c0, uint8_t c1, uint8_t c2, uint8_t a,
                          bool rgb_order) {
  if (rgb_order) return bgra_pixel{c2, c1, c0, a};
  return bgra_pixel{c0, c1, c2, a};
}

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
