#include "input/input.h"
#include "input/display_rect.h"
#include "input/keymap.h"

#if defined(__APPLE__)

#include <ApplicationServices/ApplicationServices.h>

#include <algorithm>
#include <cmath>
#include <set>
#include <string>
#include <vector>

#include "input/pointer_buttons.h"
#include "util.h"

namespace molink {
namespace {

// The ANSI/ISO/JIS key-code table lives in keymap.cpp so the same data is
// unit-tested on every platform.

// CoreGraphics numbers the buttons it can address as left (0), right (1) and
// "other" 2..31. The protocol's numbering is the browser's (1 left, 2 middle,
// 3 right, 4/5 back/forward), so the side buttons land on "other" 3 and 4.
CGMouseButton cg_button(int button) {
  switch (button) {
    case 1:
      return kCGMouseButtonLeft;
    case 2:
      return kCGMouseButtonCenter;
    case 3:
      return kCGMouseButtonRight;
    default:
      return static_cast<CGMouseButton>(button - 1);
  }
}

// A press/release is one event class per button; everything that is not the
// left or right button is "other", including the side buttons.
CGEventType button_event(int button, bool down) {
  if (button == 1) {
    return down ? kCGEventLeftMouseDown : kCGEventLeftMouseUp;
  }
  if (button == 3) {
    return down ? kCGEventRightMouseDown : kCGEventRightMouseUp;
  }
  return down ? kCGEventOtherMouseDown : kCGEventOtherMouseUp;
}

// Motion while a button is down must be a *dragged* event. Posting
// kCGEventMouseMoved with a button logically down makes the window server
// update the pointer, but the application never receives mouseDragged:, so
// dragging a window, a selection or a scrollbar does nothing on macOS.
CGEventType drag_event(int button) {
  if (button == 1) return kCGEventLeftMouseDragged;
  if (button == 3) return kCGEventRightMouseDragged;
  return kCGEventOtherMouseDragged;
}

class macos_input final : public input_injector {
 public:
  ~macos_input() override { release_all(); }

  bool available() const override { return true; }
  std::string backend() const override { return "cgevent"; }

  // Accessibility (TCC) decides whether CGEventPost is delivered at all. Read
  // it per call so a grant made while moLink runs clears the note, and a
  // revoked one shows up before the next session.
  const char* note() const override {
    if (AXIsProcessTrusted()) return nullptr;
    return "macOS discards synthetic events until this app is enabled in "
           "System Settings > Privacy & Security > Accessibility; keystrokes "
           "and clicks reach nothing while the grant is missing.";
  }

  void set_display_rect(int x, int y, int width, int height) override {
    if (width <= 0 || height <= 0) {
      has_display_ = false;
      return;
    }
    display_bounds_ = CGRectMake(static_cast<CGFloat>(x),
                                 static_cast<CGFloat>(y),
                                 static_cast<CGFloat>(width),
                                 static_cast<CGFloat>(height));
    has_display_ = true;
  }

  status move(double nx, double ny) override {
    if (nx < 0.0 || nx > 1.0 || ny < 0.0 || ny > 1.0) return status::rejected;
    const CGRect bounds =
        has_display_ ? display_bounds_ : CGDisplayBounds(CGMainDisplayID());
    if (bounds.size.width <= 0 || bounds.size.height <= 0) {
      return status::unavailable;
    }
    const CGPoint point =
        CGPointMake(bounds.origin.x + nx * bounds.size.width,
                    bounds.origin.y + ny * bounds.size.height);
    // Motion during a press is a drag, and the button that went down first
    // owns it for the whole gesture (see pointer_buttons).
    const int drag = held_buttons_.drag_button();
    const CGEventType type = drag == 0 ? kCGEventMouseMoved : drag_event(drag);
    CGEventRef event =
        CGEventCreateMouseEvent(nullptr, type, point, cg_button(drag == 0 ? 1 : drag));
    if (event == nullptr) return status::unavailable;
    CGEventPost(kCGHIDEventTap, event);
    CFRelease(event);
    // An absolute move places the pointer; the part of the last gesture that
    // had not become a pixel yet belongs to the place it just left.
    carry_.reset();
    return status::ok;
  }

  status move_relative(double fx, double fy) override {
    const CGRect bounds =
        has_display_ ? display_bounds_ : CGDisplayBounds(CGMainDisplayID());
    if (bounds.size.width <= 0 || bounds.size.height <= 0) {
      return status::unavailable;
    }
    const relative_delta step =
        carry_.step(fx, fy, static_cast<int>(bounds.size.width),
                    static_cast<int>(bounds.size.height));
    if (step.dx == 0 && step.dy == 0) return status::ok;
    const CGPoint from = current_pointer();
    const CGPoint to = CGPointMake(from.x + step.dx, from.y + step.dy);
    // Motion during a press is a drag here too, so a viewer dragging inside a
    // 3D scene keeps the button semantics of `move`.
    const int drag = held_buttons_.drag_button();
    const CGEventType type = drag == 0 ? kCGEventMouseMoved : drag_event(drag);
    CGEventRef event = CGEventCreateMouseEvent(
        nullptr, type, to, cg_button(drag == 0 ? 1 : drag));
    if (event == nullptr) return status::unavailable;
    // Quartz needs the delta fields next to the destination point: a window
    // server only reads the position, but the application that asked for a
    // captured pointer reads `deltaX`/`deltaY`. Without them the pointer
    // visibly moves and the scene still sees no motion.
    CGEventSetIntegerValueField(event, kCGMouseEventDeltaX, step.dx);
    CGEventSetIntegerValueField(event, kCGMouseEventDeltaY, step.dy);
    CGEventPost(kCGHIDEventTap, event);
    CFRelease(event);
    return status::ok;
  }

  bool relative_motion() const override { return true; }

  status button(int button_number, bool down) override {
    if (button_number < 1 || button_number > 5) return status::rejected;
    const CGPoint point = current_pointer();
    CGEventRef event = CGEventCreateMouseEvent(
        nullptr, button_event(button_number, down), point,
        cg_button(button_number));
    if (event == nullptr) return status::unavailable;
    CGEventPost(kCGHIDEventTap, event);
    CFRelease(event);
    if (down) held_buttons_.press(button_number);
    else held_buttons_.release(button_number);
    return status::ok;
  }

  status wheel(int dx, int dy) override {
    const int vertical = std::clamp(dy, -10, 10);
    const int horizontal = std::clamp(dx, -10, 10);
    if (vertical == 0 && horizontal == 0) return status::ok;
    CGEventRef event = CGEventCreateScrollWheelEvent(
        nullptr, kCGScrollEventUnitLine, 2, -vertical, horizontal);
    if (event == nullptr) return status::unavailable;
    CGEventPost(kCGHIDEventTap, event);
    CFRelease(event);
    return status::ok;
  }

  status key(const std::string& code, bool down) override {
    const key_lookup mapping = lookup_key(keymap_platform::macos, code);
    // An unsupported code (for example PrintScreen, which has no Carbon key
    // code) still rejects with the key's name instead of being dropped.
    if (!mapping.found || mapping.unsupported) return status::rejected;
    // macOS keypad keys always produce digits; there is no NumLock state to
    // compensate for, unlike Windows and X11.
    const CGKeyCode keycode = static_cast<CGKeyCode>(mapping.value);
    CGEventRef event = CGEventCreateKeyboardEvent(nullptr, keycode, down);
    if (event == nullptr) return status::unavailable;
    CGEventPost(kCGHIDEventTap, event);
    CFRelease(event);
    if (down) held_keys_.insert(keycode);
    else held_keys_.erase(keycode);
    return status::ok;
  }

  status text(const std::string& utf8) override {
    const std::vector<uint32_t> codepoints = utf8_codepoints(utf8);
    if (codepoints.empty()) return status::rejected;
    std::u16string utf16;
    utf16.reserve(codepoints.size());
    for (uint32_t cp : codepoints) {
      if (cp <= 0xffff) {
        utf16.push_back(static_cast<char16_t>(cp));
      } else {
        cp -= 0x10000;
        utf16.push_back(static_cast<char16_t>(0xd800 + (cp >> 10)));
        utf16.push_back(static_cast<char16_t>(0xdc00 + (cp & 0x3ff)));
      }
    }

    CGEventRef down = CGEventCreateKeyboardEvent(nullptr, 0, true);
    if (down == nullptr) return status::unavailable;
    CGEventKeyboardSetUnicodeString(
        down, static_cast<UniCharCount>(utf16.size()),
        reinterpret_cast<const UniChar*>(utf16.data()));
    CGEventPost(kCGHIDEventTap, down);
    CFRelease(down);

    CGEventRef up = CGEventCreateKeyboardEvent(nullptr, 0, false);
    if (up != nullptr) {
      CGEventKeyboardSetUnicodeString(
          up, static_cast<UniCharCount>(utf16.size()),
          reinterpret_cast<const UniChar*>(utf16.data()));
      CGEventPost(kCGHIDEventTap, up);
      CFRelease(up);
    }
    return status::ok;
  }

  void release_all() override {
    for (const int button : held_buttons_.held_in_order()) {
      CGEventRef event = CGEventCreateMouseEvent(
          nullptr, button_event(button, false), current_pointer(),
          cg_button(button));
      if (event != nullptr) {
        CGEventPost(kCGHIDEventTap, event);
        CFRelease(event);
      }
    }
    held_buttons_.clear();
    // Nothing of the gesture is left to carry once everything is released.
    carry_.reset();
    for (const CGKeyCode keycode : held_keys_) {
      CGEventRef event = CGEventCreateKeyboardEvent(nullptr, keycode, false);
      if (event != nullptr) {
        CGEventPost(kCGHIDEventTap, event);
        CFRelease(event);
      }
    }
    held_keys_.clear();
  }

 private:
  static CGPoint current_pointer() {
    CGEventRef event = CGEventCreate(nullptr);
    if (event == nullptr) return CGPointMake(0, 0);
    const CGPoint point = CGEventGetLocation(event);
    CFRelease(event);
    return point;
  }

  pointer_buttons held_buttons_;
  /// The sub-pixel rest of the viewer's locked steps; see `relative_carry`.
  relative_carry carry_;
  std::set<CGKeyCode> held_keys_;
  CGRect display_bounds_{};
  bool has_display_ = false;
};

}  // namespace

std::unique_ptr<input_injector> make_macos_input(std::string&) {
  return std::unique_ptr<input_injector>(new macos_input());
}

}  // namespace molink

#else  // !__APPLE__

namespace molink {
std::unique_ptr<input_injector> make_macos_input(std::string& err) {
  err = "built without macOS input support";
  return nullptr;
}
}  // namespace molink

#endif
