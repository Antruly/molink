#pragma once

#include <cstddef>
#include <vector>

namespace molink {

/// The mouse buttons a session holds, in the order they went down.
///
/// Platforms differ in what a motion event means while a button is down:
/// X11 and Windows hand the application a motion event and let it decide,
/// while macOS has a separate event class (`kCGEventLeftMouseDragged` and
/// friends) and an application that receives `kCGEventMouseMoved` mid-press
/// never sees a drag at all. The injector therefore has to pick the event
/// class per motion, and it has to keep picking the same one for the whole
/// gesture: the button that started the drag owns it, so releasing a second
/// button mid-drag does not switch the class under the application.
class pointer_buttons {
 public:
  /// Records a button-down. A repeated press of a held button is a no-op, so
  /// auto-repeat cannot reorder the drag owner.
  void press(int button) {
    if (!held(button)) held_.push_back(button);
  }

  /// Records a button-up. Releasing a button that is not held is ignored.
  void release(int button) {
    for (std::size_t i = 0; i < held_.size(); ++i) {
      if (held_[i] == button) {
        held_.erase(held_.begin() + static_cast<std::ptrdiff_t>(i));
        return;
      }
    }
  }

  bool held(int button) const {
    for (const int value : held_) {
      if (value == button) return true;
    }
    return false;
  }

  /// The protocol button number (1 left, 2 middle, 3 right, 4/5 side) that
  /// owns the current drag, or 0 when nothing is down.
  int drag_button() const { return held_.empty() ? 0 : held_.front(); }

  /// Oldest first; used to synthesize the button-up events of a disconnect.
  std::vector<int> held_in_order() const { return held_; }

  std::size_t size() const { return held_.size(); }
  void clear() { held_.clear(); }

 private:
  std::vector<int> held_;
};

}  // namespace molink
