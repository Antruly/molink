#include "input/input.h"

#if MOLINK_HAVE_WAYLAND

#include <cstdint>
#include <set>
#include <string>
#include <vector>

#include "input/keymap.h"
#include "input/text_encoding.h"
#include "util.h"
#include "wayland/portal.h"
#include "wayland/wayland_math.h"

namespace molink {
namespace {

class wayland_input final : public input_injector {
 public:
  bool available() const override {
    return wayland::portal::instance().input_available();
  }
  std::string backend() const override { return "wayland-portal"; }

  status move(double nx, double ny) override {
    if (!wayland::portal::instance().has_pointer()) return status::rejected;
    const std::vector<wayland::portal_stream> streams =
        wayland::portal::instance().streams();
    if (streams.empty()) return status::unavailable;
    const wayland::portal_stream& stream = streams.front();
    const int width = stream.logical_width > 0 ? stream.logical_width
                                               : stream.width;
    const int height = stream.logical_height > 0 ? stream.logical_height
                                                 : stream.height;
    if (width <= 1 || height <= 1) return status::unavailable;
    const double x = wayland::absolute_axis(nx, width);
    const double y = wayland::absolute_axis(ny, height);
    return wayland::portal::instance().pointer_absolute(stream, x, y)
               ? status::ok
               : status::unavailable;
  }

  status button(int button, bool down) override {
    if (!wayland::portal::instance().has_pointer()) return status::rejected;
    const int code = wayland::evdev_button_code(button);
    if (code == 0) return status::rejected;
    if (!wayland::portal::instance().pointer_button(code, down)) {
      return status::unavailable;
    }
    if (down) {
      buttons_.insert(code);
    } else {
      buttons_.erase(code);
    }
    return status::ok;
  }

  status wheel(int dx, int dy) override {
    if (!wayland::portal::instance().has_pointer()) return status::rejected;
    bool ok = true;
    if (dy != 0) ok = wayland::portal::instance().pointer_axis(0, dy) && ok;
    if (dx != 0) ok = wayland::portal::instance().pointer_axis(1, dx) && ok;
    return ok ? status::ok : status::unavailable;
  }

  status key(const std::string& code, bool down) override {
    if (!wayland::portal::instance().has_keyboard()) return status::rejected;
    const key_lookup mapping = lookup_key(keymap_platform::x11, code);
    if (!mapping.found || mapping.unsupported) return status::rejected;
    const uint32_t evdev = wayland::x11_to_evdev_keycode(mapping.keycode);
    if (evdev == 0) return status::rejected;
    if (!wayland::portal::instance().keyboard_keycode(evdev, down)) {
      return status::unavailable;
    }
    if (down) {
      keys_.insert(evdev);
    } else {
      keys_.erase(evdev);
    }
    return status::ok;
  }

  status text(const std::string& utf8) override {
    if (!wayland::portal::instance().has_keyboard()) return status::rejected;
    const std::vector<uint32_t> codepoints = utf8_codepoints(utf8);
    if (codepoints.empty()) return status::rejected;
    bool ok = true;
    for (const uint32_t codepoint : codepoints) {
      const uint32_t keysym = x11_unicode_keysym(codepoint);
      if (keysym == 0) continue;
      // The compositor maps the keysym through the active layout. Not every
      // Unicode key can be represented there, but the ones it can produce are
      // typed with the user's own keyboard layout.
      ok = wayland::portal::instance().keyboard_keysym(keysym, true) && ok;
      ok = wayland::portal::instance().keyboard_keysym(keysym, false) && ok;
    }
    return ok ? status::ok : status::unavailable;
  }

  void set_display_rect(int x, int y, int width, int height) override {
    // Absolute input is already relative to the portal stream, so monitor
    // offsets from the X11/RandR layout do not apply.
    (void)x;
    (void)y;
    (void)width;
    (void)height;
  }

  void release_all() override {
    for (const int button : buttons_) {
      wayland::portal::instance().pointer_button(button, false);
    }
    buttons_.clear();
    for (const uint32_t key : keys_) {
      wayland::portal::instance().keyboard_keycode(key, false);
    }
    keys_.clear();
  }

 private:
  std::set<int> buttons_;
  std::set<uint32_t> keys_;
};

}  // namespace

std::unique_ptr<input_injector> make_wayland_input(std::string& err) {
  wayland::portal& portal = wayland::portal::instance();
  if (!portal.start(err)) return nullptr;
  if (!portal.input_available()) {
    err = "the portal session did not grant keyboard or pointer access";
    return nullptr;
  }
  return std::make_unique<wayland_input>();
}

}  // namespace molink

#else  // !MOLINK_HAVE_WAYLAND

namespace molink {

std::unique_ptr<input_injector> make_wayland_input(std::string& err) {
  err = "built without xdg-desktop-portal input support";
  return nullptr;
}

}  // namespace molink

#endif  // MOLINK_HAVE_WAYLAND
