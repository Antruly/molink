#include "input/input.h"

#if MOLINK_HAVE_X11

#include <X11/Xlib.h>
#include <X11/keysym.h>

#include <dlfcn.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <set>
#include <string>
#include <vector>

#include "util.h"
#include "diag_log.h"
#include "input/input.h"
#include "input/display_rect.h"
#include "input/input_event.h"
#include "input/keymap.h"
#include "input/text_encoding.h"
#include "platform/x11_threads.h"
#include "platform/x11_ledger.h"

namespace molink {
namespace {

/// libXtst ships as a runtime library without headers on many systems.
/// XTEST's entry points are stable across 1.x, so resolve them dynamically.
using XTestFakeMotionEventFn = int (*)(Display*, int, int, int, unsigned long);
using XTestFakeRelativeMotionEventFn = int (*)(Display*, int, int,
                                               unsigned long);
using XTestFakeButtonEventFn = int (*)(Display*, unsigned int, int,
                                       unsigned long);
using XTestFakeKeyEventFn = int (*)(Display*, unsigned int, int,
                                    unsigned long);
using XTestQueryExtensionFn = int (*)(Display*, int*, int*, int*, int*);

/// Map a browser KeyboardEvent.code to an X keysym name. The browser sends the
/// physical key, so the base (unshifted) symbol is correct: modifiers are
/// injected as separate key events, and the X server applies them. The table
/// lives in keymap.cpp so the same data is unit-tested on every platform.

class x11_input final : public input_injector {
 public:
  static std::unique_ptr<x11_input> create(std::string& err) {
    std::unique_ptr<x11_input> input(new x11_input());
    if (!input->init(err)) return nullptr;
    return input;
  }

  ~x11_input() override {
    release_all();
    platform::x11_call_guard xlib;
    if (display_ != nullptr) {
      platform::x11_forget_display(display_);
      XCloseDisplay(display_);
    }
    if (lib_ != nullptr) dlclose(lib_);
  }

  bool available() const override { return display_ != nullptr; }
  std::string backend() const override { return "xtest"; }

  void set_display_rect(int x, int y, int width, int height) override {
    std::lock_guard<std::mutex> lock(mutex_);
    display_x_ = x;
    display_y_ = y;
    display_w_ = width;
    display_h_ = height;
  }

  void set_lock_state(int caps, int num) override {
    std::lock_guard<std::mutex> lock(mutex_);
    platform::x11_call_guard xlib;
    if (display_ == nullptr) return;
    if (caps < 0 && num < 0) return;
    const int host_caps = caps_keycode_ != 0 ? (caps_on() ? 1 : 0) : -1;
    const int host_num = numlock_keycode_ != 0 ? (numlock_on() ? 1 : 0) : -1;
    if (!lock_restore_valid_) {
      // Remember what the session found. The first alignment is also the only
      // one that may set the baseline: later callers only move the state the
      // session itself owns, and release_all() puts this back.
      lock_restore_caps_ = host_caps == 1;
      lock_restore_num_ = host_num == 1;
      lock_restore_valid_ = true;
    }
    if (caps >= 0) client_caps_ = caps;
    if (num >= 0) client_num_ = num;
    const lock_alignment plan =
        plan_lock_alignment(host_caps, host_num, caps, num);
    if (plan.caps) tap_key(caps_keycode_);
    if (plan.num) tap_numlock();
    if (plan.any()) {
      std::fprintf(stderr,
                   "input: locks aligned to viewer caps=%d num=%d (host was "
                   "%d/%d)\n",
                   caps, num, host_caps, host_num);
      diag().log(diag_level::info, "input.locks", "viewer lock state adopted",
                 {{"caps", std::to_string(caps)},
                  {"num", std::to_string(num)},
                  {"host_caps", std::to_string(host_caps)},
                  {"host_num", std::to_string(host_num)}});
    }
  }

  status move(double nx, double ny) override {
    std::lock_guard<std::mutex> lock(mutex_);
    platform::x11_call_guard xlib;
    if (display_ == nullptr) return status::unavailable;
    if (nx < 0.0 || nx > 1.0 || ny < 0.0 || ny > 1.0) {
      return status::rejected;
    }
    const int width =
        display_w_ > 0 ? display_w_ : DisplayWidth(display_, screen_);
    const int height =
        display_h_ > 0 ? display_h_ : DisplayHeight(display_, screen_);
    if (width <= 0 || height <= 0) return status::unavailable;
    const int x =
        display_x_ + static_cast<int>(std::lround(nx * (width - 1)));
    const int y =
        display_y_ + static_cast<int>(std::lround(ny * (height - 1)));
    fake_motion_(display_, screen_, x, y, CurrentTime);
    XFlush(display_);
    // An absolute move places the pointer; the part of the last gesture that
    // had not become a pixel yet belongs to the place it just left.
    carry_.reset();
    return status::ok;
  }

  status move_relative(double fx, double fy) override {
    std::lock_guard<std::mutex> lock(mutex_);
    platform::x11_call_guard xlib;
    if (display_ == nullptr || fake_relative_ == nullptr) {
      return status::unavailable;
    }
    const int width =
        display_w_ > 0 ? display_w_ : DisplayWidth(display_, screen_);
    const int height =
        display_h_ > 0 ? display_h_ : DisplayHeight(display_, screen_);
    const relative_delta step = carry_.step(fx, fy, width, height);
    if (step.dx == 0 && step.dy == 0) return status::ok;
    fake_relative_(display_, step.dx, step.dy, CurrentTime);
    XFlush(display_);
    return status::ok;
  }

  bool relative_motion() const override { return fake_relative_ != nullptr; }

  status button(int button_number, bool down) override {
    std::lock_guard<std::mutex> lock(mutex_);
    platform::x11_call_guard xlib;
    if (display_ == nullptr) return status::unavailable;
    if (button_number < 1 || button_number > 9) return status::rejected;
    // The protocol uses the Windows numbering for the side buttons (4 back,
    // 5 forward). X11 calls the same physical buttons 8 and 9; its 4..7 are
    // the wheel, which the `wheel` event injects directly.
    unsigned int xbutton = static_cast<unsigned int>(button_number);
    if (button_number == 4) xbutton = 8;
    else if (button_number == 5) xbutton = 9;
    fake_button_(display_, xbutton, down ? True : False, CurrentTime);
    XFlush(display_);
    if (down) held_buttons_.insert(static_cast<int>(xbutton));
    else held_buttons_.erase(static_cast<int>(xbutton));
    return status::ok;
  }

  status wheel(int dx, int dy) override {
    std::lock_guard<std::mutex> lock(mutex_);
    platform::x11_call_guard xlib;
    if (display_ == nullptr) return status::unavailable;
    // X11 maps wheel notches to buttons 4/5 (vertical) and 6/7 (horizontal).
    const int vertical = std::clamp(dy, -10, 10);
    const int horizontal = std::clamp(dx, -10, 10);
    for (int i = 0; i < std::abs(vertical); ++i) {
      const unsigned b = vertical > 0 ? 5 : 4;
      fake_button_(display_, b, True, CurrentTime);
      fake_button_(display_, b, False, CurrentTime);
    }
    for (int i = 0; i < std::abs(horizontal); ++i) {
      const unsigned b = horizontal > 0 ? 7 : 6;
      fake_button_(display_, b, True, CurrentTime);
      fake_button_(display_, b, False, CurrentTime);
    }
    XFlush(display_);
    return status::ok;
  }

  status key(const std::string& code, bool down) override {
    std::lock_guard<std::mutex> lock(mutex_);
    platform::x11_call_guard xlib;
    if (display_ == nullptr) return status::unavailable;
    const key_lookup mapping = lookup_key(keymap_platform::x11, code);
    // Unknown and explicitly unsupported codes both reject, so the host can
    // name the key in its `bad_input` reply instead of dropping it.
    if (!mapping.found || mapping.unsupported) return status::rejected;

    KeyCode keycode = 0;
    if (layout_keymap_) {
      // Compatibility path: resolve the character through the host layout.
      if (mapping.keysym.empty()) return status::rejected;
      const KeySym symbol = XStringToKeysym(mapping.keysym.c_str());
      if (symbol == NoSymbol) return status::rejected;
      keycode = XKeysymToKeycode(display_, symbol);
    } else {
      // Physical path: evdev + 8 is the position in the X server's keymap,
      // so a German or AZERTY layout does not move the key.
      keycode = static_cast<KeyCode>(mapping.keycode);
    }
    if (keycode == 0) return status::rejected;

    const bool numlock_sensitive = key_depends_on_numlock(code);
    // An explicit NumLock press owns the state from here on.
    if (keycode == numlock_keycode_) {
      numlock_forced_ = false;
      numlock_held_.clear();
    }
    // A viewer that reports its lock state has already been aligned by
    // set_lock_state(), so the host's NumLock now means the same thing as the
    // viewer's. Forcing it on for a keypad key would then turn the navigation
    // key the viewer pressed (NumLock off) into a digit.
    if (down && numlock_sensitive && numlock_keycode_ != 0 &&
        client_num_ < 0 && !numlock_on()) {
      // With NumLock off the keypad keycode resolves to KP_End/KP_Down/... .
      // Turn NumLock on for the press and restore the host state on release.
      tap_numlock();
      numlock_forced_ = true;
      std::fprintf(stderr,
                   "input: numlock was off; enabled it for %s (restored on "
                   "release)\n",
                   code.c_str());
    }
    if (numlock_sensitive) {
      if (down) numlock_held_.insert(keycode);
      else numlock_held_.erase(keycode);
    }

    fake_key_(display_, keycode, down ? True : False, CurrentTime);
    XFlush(display_);
    if (down) held_keys_.insert(keycode);
    else held_keys_.erase(keycode);

    // A viewer that presses the lock key itself is telling the host what the
    // keyboard should do from now on. Read the state back as the new baseline
    // so a disconnect does not flip it again, and keep the reported client
    // state in step with the toggle we just performed.
    if (down && (keycode == numlock_keycode_ || keycode == caps_keycode_)) {
      XSync(display_, False);
      if (keycode == caps_keycode_) {
        if (client_caps_ >= 0) client_caps_ = caps_on() ? 1 : 0;
      } else if (client_num_ >= 0) {
        client_num_ = numlock_on() ? 1 : 0;
      }
      lock_restore_valid_ = false;
    }

    if (!down && numlock_sensitive && numlock_held_.empty() && numlock_forced_) {
      if (numlock_on()) tap_numlock();
      numlock_forced_ = false;
      std::fprintf(stderr,
                   "input: numlock restored to off after keypad input\n");
    }
    return status::ok;
  }

  status text(const std::string& utf8) override {
    std::lock_guard<std::mutex> lock(mutex_);
    platform::x11_call_guard xlib;
    if (display_ == nullptr) return status::unavailable;
    const std::vector<uint32_t> codepoints = utf8_codepoints(utf8);
    if (codepoints.empty()) return status::rejected;

    int min_keycode = 0;
    int max_keycode = 0;
    XDisplayKeycodes(display_, &min_keycode, &max_keycode);
    if (max_keycode <= min_keycode) return status::unavailable;
    const KeyCode spare = static_cast<KeyCode>(max_keycode);

    int per_keycode = 0;
    KeySym* original = XGetKeyboardMapping(display_, spare, 1, &per_keycode);

    for (uint32_t cp : codepoints) {
      const KeySym symbol = x11_unicode_keysym(cp);
      if (symbol == NoSymbol) continue;
      KeySym symbols[2] = {symbol, symbol};
      XChangeKeyboardMapping(display_, spare, 2, symbols, 1);
      XSync(display_, False);
      fake_key_(display_, spare, True, CurrentTime);
      fake_key_(display_, spare, False, CurrentTime);
      XSync(display_, False);
    }

    if (original != nullptr && per_keycode > 0) {
      XChangeKeyboardMapping(display_, spare, per_keycode, original, 1);
      XFree(original);
    } else {
      KeySym none[2] = {NoSymbol, NoSymbol};
      XChangeKeyboardMapping(display_, spare, 2, none, 1);
    }
    XSync(display_, False);
    return status::ok;
  }

  void release_all() override {
    std::lock_guard<std::mutex> lock(mutex_);
    platform::x11_call_guard xlib;
    if (display_ == nullptr) return;
    for (const int b : held_buttons_) {
      fake_button_(display_, static_cast<unsigned>(b), False, CurrentTime);
    }
    held_buttons_.clear();
    // Nothing of the gesture is left to carry once everything is released.
    carry_.reset();
    for (const KeyCode k : held_keys_) {
      fake_key_(display_, k, False, CurrentTime);
    }
    held_keys_.clear();
    // Never strand the host with NumLock on because the client disconnected
    // while a keypad key was held.
    if (numlock_forced_) {
      if (numlock_on()) tap_numlock();
      numlock_forced_ = false;
      std::fprintf(stderr,
                   "input: numlock restored to off after input release\n");
    }
    numlock_held_.clear();
    // Put the viewer's CapsLock/NumLock alignment back the way the session
    // found it. A viewer that pressed the lock key itself cleared the
    // baseline, so an explicit choice by the user is left alone.
    if (lock_restore_valid_) {
      restore_lock_keys();
      lock_restore_valid_ = false;
      client_caps_ = -1;
      client_num_ = -1;
    }
    XFlush(display_);
  }

 private:
  x11_input() = default;

  /// One-time check that the server's keymap really uses the evdev positions.
  /// Only the keys every desktop has are checked: a server that remaps them
  /// would make physical injection type the wrong characters, so it keeps the
  /// old layout lookup instead. Media/extra keys are not a reason to abandon
  /// physical mapping.
  bool validate_static_keymap() {
    int min_keycode = 0;
    int max_keycode = 0;
    XDisplayKeycodes(display_, &min_keycode, &max_keycode);
    if (max_keycode < min_keycode) return false;
    int per_keycode = 0;
    KeySym* map = XGetKeyboardMapping(
        display_, static_cast<KeyCode>(min_keycode),
        max_keycode - min_keycode + 1, &per_keycode);
    if (map == nullptr || per_keycode <= 0) {
      if (map != nullptr) XFree(map);
      return false;
    }
    static const char* const kCoreCodes[] = {
        "KeyA",   "KeyM",    "KeyY",       "KeyZ",     "Digit1",
        "Digit0", "Escape",  "Enter",      "Tab",      "Space",
        "ShiftLeft", "ControlLeft", "AltLeft", "ArrowLeft", "Backslash",
        "Semicolon", "IntlBackslash"};
    bool valid = true;
    for (const char* code : kCoreCodes) {
      const key_lookup mapping = lookup_key(keymap_platform::x11, code);
      if (!mapping.found || mapping.unsupported ||
          mapping.keycode < static_cast<unsigned int>(min_keycode) ||
          mapping.keycode > static_cast<unsigned int>(max_keycode)) {
        valid = false;
        break;
      }
      const KeySym first =
          map[(mapping.keycode - static_cast<unsigned int>(min_keycode)) *
              static_cast<unsigned int>(per_keycode)];
      if (first == NoSymbol) {
        valid = false;
        break;
      }
    }
    XFree(map);
    return valid;
  }

  /// NumLock is a server lock modifier. Find the modifier bit it occupies so
  /// the state can be queried without assuming Mod2 (layouts differ).
  bool numlock_on() {
    if (numlock_mask_ == 0) return true;
    Window root = None;
    Window child = None;
    int root_x = 0;
    int root_y = 0;
    int win_x = 0;
    int win_y = 0;
    unsigned int state = 0;
    if (!XQueryPointer(display_, DefaultRootWindow(display_), &root, &child,
                       &root_x, &root_y, &win_x, &win_y, &state)) {
      return true;  // cannot tell; do not toggle the host state blindly
    }
    return (state & numlock_mask_) != 0;
  }

  void tap_numlock() {
    fake_key_(display_, numlock_keycode_, True, CurrentTime);
    fake_key_(display_, numlock_keycode_, False, CurrentTime);
    XSync(display_, False);
  }

  void tap_key(KeyCode keycode) {
    if (keycode == 0) return;
    fake_key_(display_, keycode, True, CurrentTime);
    fake_key_(display_, keycode, False, CurrentTime);
    XSync(display_, False);
  }

  /// CapsLock is the Lock modifier; the mask is fixed by the protocol, but it
  /// is looked up with the keycode so a remapped server still reads correctly.
  bool caps_on() {
    if (caps_mask_ == 0) return false;
    return (pointer_state() & caps_mask_) != 0;
  }

  unsigned int pointer_state() {
    Window root = None;
    Window child = None;
    int root_x = 0;
    int root_y = 0;
    int win_x = 0;
    int win_y = 0;
    unsigned int state = 0;
    if (!XQueryPointer(display_, DefaultRootWindow(display_), &root, &child,
                       &root_x, &root_y, &win_x, &win_y, &state)) {
      return 0;
    }
    return state;
  }

  /// Puts CapsLock/NumLock back to the state the session found on the host.
  /// Reads the live state first: an application or the host's own user may
  /// have moved it in the meantime, and a blind tap would then flip it.
  void restore_lock_keys() {
    if (caps_keycode_ != 0 && caps_on() != lock_restore_caps_) {
      tap_key(caps_keycode_);
    }
    if (numlock_keycode_ != 0 && numlock_on() != lock_restore_num_) {
      tap_numlock();
    }
    std::fprintf(stderr,
                 "input: locks restored to host caps=%d num=%d\n",
                 lock_restore_caps_ ? 1 : 0, lock_restore_num_ ? 1 : 0);
  }

  bool init(std::string& err) {
    platform::x11_call_guard xlib;
    lib_ = dlopen("libXtst.so.6", RTLD_NOW | RTLD_LOCAL);
    if (lib_ == nullptr) {
      err = "libXtst.so.6 is not available";
      return false;
    }
    fake_motion_ = reinterpret_cast<XTestFakeMotionEventFn>(
        dlsym(lib_, "XTestFakeMotionEvent"));
    // Optional: libXtst has shipped it since 1.0, but a host without it still
    // injects absolute motion, so its absence must not fail the backend. The
    // welcome's `input_relative` reports what was found here.
    fake_relative_ = reinterpret_cast<XTestFakeRelativeMotionEventFn>(
        dlsym(lib_, "XTestFakeRelativeMotionEvent"));
    fake_button_ = reinterpret_cast<XTestFakeButtonEventFn>(
        dlsym(lib_, "XTestFakeButtonEvent"));
    fake_key_ =
        reinterpret_cast<XTestFakeKeyEventFn>(dlsym(lib_, "XTestFakeKeyEvent"));
    auto query = reinterpret_cast<XTestQueryExtensionFn>(
        dlsym(lib_, "XTestQueryExtension"));
    if (fake_motion_ == nullptr || fake_button_ == nullptr ||
        fake_key_ == nullptr || query == nullptr) {
      err = "libXtst is missing the XTEST entry points";
      return false;
    }

    const char* requested = std::getenv("MOLINK_DISPLAY");
    // XTest writes on the session threads while capture and clipboard own their
    // own connections; libX11 must lock first (platform/x11_threads.h).
    platform::x11_init_threads();
    display_ = XOpenDisplay(requested);
    if (display_ == nullptr) {
      err = "cannot open an X display for input injection";
      return false;
    }
    platform::x11_note_display("input", display_);
    screen_ = DefaultScreen(display_);

    // The default path injects physical X key codes (evdev + 8), which do not
    // move when the host layout changes. `MOLINK_KEYMAP=layout` restores the
    // old character-based lookup through the host's current layout.
    const char* keymap_mode = std::getenv("MOLINK_KEYMAP");
    layout_keymap_ =
        keymap_mode != nullptr && std::strcmp(keymap_mode, "layout") == 0;
    if (!layout_keymap_ && !validate_static_keymap()) {
      layout_keymap_ = true;
      std::fprintf(stderr,
                   "input: X server key codes do not match the evdev layout; "
                   "falling back to layout lookup\n");
    }

    numlock_keycode_ =
        layout_keymap_
            ? XKeysymToKeycode(display_, XK_Num_Lock)
            : static_cast<KeyCode>(
                  lookup_key(keymap_platform::x11, "NumLock").keycode);
    caps_keycode_ =
        layout_keymap_
            ? XKeysymToKeycode(display_, XK_Caps_Lock)
            : static_cast<KeyCode>(
                  lookup_key(keymap_platform::x11, "CapsLock").keycode);
    if (numlock_keycode_ != 0 || caps_keycode_ != 0) {
      if (XModifierKeymap* map = XGetModifierMapping(display_)) {
        for (int mod = 0; mod < 8; ++mod) {
          for (int key = 0; key < map->max_keypermod; ++key) {
            const KeyCode mapped = map->modifiermap[mod * map->max_keypermod + key];
            if (numlock_keycode_ != 0 && mapped == numlock_keycode_) {
              numlock_mask_ |= 1u << mod;
            }
            if (caps_keycode_ != 0 && mapped == caps_keycode_) {
              caps_mask_ |= 1u << mod;
            }
          }
        }
        XFreeModifiermap(map);
      }
    }

    int event_base = 0;
    int error_base = 0;
    int major = 0;
    int minor = 0;
    if (!query(display_, &event_base, &error_base, &major, &minor)) {
      err = "the X server does not support XTEST";
      return false;
    }
    return true;
  }

  void* lib_ = nullptr;
  Display* display_ = nullptr;
  int screen_ = 0;
  int display_x_ = 0;
  int display_y_ = 0;
  int display_w_ = 0;
  int display_h_ = 0;
  XTestFakeMotionEventFn fake_motion_ = nullptr;
  XTestFakeRelativeMotionEventFn fake_relative_ = nullptr;
  XTestFakeButtonEventFn fake_button_ = nullptr;
  XTestFakeKeyEventFn fake_key_ = nullptr;
  std::mutex mutex_;
  std::set<int> held_buttons_;
  std::set<unsigned> held_keys_;
  /// The sub-pixel rest of the viewer's locked steps; see `relative_carry`.
  relative_carry carry_;
  KeyCode numlock_keycode_ = 0;
  unsigned int numlock_mask_ = 0;
  KeyCode caps_keycode_ = 0;
  unsigned int caps_mask_ = 0;
  bool layout_keymap_ = false;
  std::set<KeyCode> numlock_held_;
  bool numlock_forced_ = false;
  /// The viewer's last reported lock state, -1 until it reports one. While it
  /// is known the host has been aligned, so the per-key NumLock compensation
  /// below must not run any more.
  int client_caps_ = -1;
  int client_num_ = -1;
  /// Set by the first alignment; release_all() restores this state.
  bool lock_restore_valid_ = false;
  bool lock_restore_caps_ = false;
  bool lock_restore_num_ = false;
};

}  // namespace

std::unique_ptr<input_injector> make_x11_input(std::string& err) {
  return x11_input::create(err);
}

}  // namespace molink

#else  // !MOLINK_HAVE_X11

namespace molink {
std::unique_ptr<input_injector> make_x11_input(std::string& err) {
  err = "built without X11 input support";
  return nullptr;
}
}  // namespace molink

#endif
