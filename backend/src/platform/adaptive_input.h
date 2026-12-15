#pragma once

#include <functional>
#include <memory>
#include <string>
#include <utility>

#include "input/input.h"

namespace molink::platform {

/// Routes input to the injector that can reach the desktop currently shown.
///
/// SendInput only works on the normal input desktop and is blocked by UIPI
/// for elevated windows. The helper pipe (SYSTEM) reaches the lock/UAC
/// desktop and elevated windows. The capture backend tells us which desktop
/// is on screen, and either backend can stand in when the other fails.
///
/// This wrapper sits in front of two injectors, so it has to answer for the
/// pair rather than for one: a capability exists when *either* side has it,
/// and a call goes to whichever desktop is showing, with the other as the
/// fallback. Every method it does not override answers with the interface
/// default instead of the backend's, which is invisible in the file where the
/// interface grew: `relative_motion()` read `false` on every Windows host, so
/// the welcome said `input_relative: false` and the viewer never offered the
/// pointer lock the SendInput backend implements; `set_lock_state()` dropped
/// the CapsLock/NumLock alignment the same way. A new virtual on
/// `input_injector` needs a line here, and `tests/adaptive_input_test.cpp`
/// fails until it has one.
class adaptive_input final : public input_injector {
 public:
  adaptive_input(std::unique_ptr<input_injector> direct,
                 std::unique_ptr<input_injector> secure,
                 std::function<bool()> secure_desktop)
      : direct_(std::move(direct)),
        secure_(std::move(secure)),
        secure_desktop_(std::move(secure_desktop)) {}

  bool available() const override {
    return (direct_ != nullptr && direct_->available()) ||
           (secure_ != nullptr && secure_->available());
  }
  std::string backend() const override {
    const input_injector* chosen = preferred();
    return chosen != nullptr ? chosen->backend() : std::string("none");
  }
  /// The note belongs to the backend that would inject right now: macOS keeps
  /// its Accessibility warning there, and the other half of the pair knows
  /// nothing about it.
  const char* note() const override {
    const input_injector* chosen = preferred();
    return chosen != nullptr ? chosen->note() : nullptr;
  }
  void set_display_rect(int x, int y, int width, int height) override {
    if (direct_) direct_->set_display_rect(x, y, width, height);
    if (secure_) secure_->set_display_rect(x, y, width, height);
  }
  /// Both halves keep their own idea of the host's lock keys, and which half
  /// runs changes with the desktop, so both are told.
  void set_lock_state(int caps, int num) override {
    if (direct_) direct_->set_lock_state(caps, num);
    if (secure_) secure_->set_lock_state(caps, num);
  }
  status move(double x, double y) override {
    return dispatch([x, y](input_injector& i) { return i.move(x, y); });
  }
  /// Relative motion is a per-backend capability, so the answer is the pair's:
  /// the welcome advertises `input_relative` from this, and a wrapper that
  /// stayed silent here told every viewer the host could only position the
  /// pointer absolutely.
  status move_relative(double fx, double fy) override {
    // Only a backend that implements a step gets asked: the helper has no
    // relative API, so routing to it first would be a round trip that can
    // only come back `unavailable`. The desktop on screen still wins when it
    // can take the step, and the other half is tried exactly once after it.
    input_injector* first = relative_backend();
    if (first == nullptr) return status::unavailable;
    const status result = first->move_relative(fx, fy);
    if (result != status::unavailable) return result;
    input_injector* second = other_relative(first);
    if (second == nullptr) return result;
    return second->move_relative(fx, fy);
  }
  bool relative_motion() const override {
    return relative_backend() != nullptr;
  }
  status button(int button, bool down) override {
    return dispatch(
        [button, down](input_injector& i) { return i.button(button, down); });
  }
  status wheel(int dx, int dy) override {
    return dispatch([dx, dy](input_injector& i) { return i.wheel(dx, dy); });
  }
  status key(const std::string& code, bool down) override {
    return dispatch(
        [&code, down](input_injector& i) { return i.key(code, down); });
  }
  status text(const std::string& utf8) override {
    return dispatch([&utf8](input_injector& i) { return i.text(utf8); });
  }
  void release_all() override {
    if (direct_) direct_->release_all();
    if (secure_) secure_->release_all();
  }

 private:
  bool prefer_secure() const {
    return secure_ != nullptr && secure_desktop_ && secure_desktop_();
  }
  input_injector* preferred() const {
    if (prefer_secure()) return secure_.get();
    return direct_ != nullptr ? direct_.get() : secure_.get();
  }
  input_injector* fallback() const {
    if (preferred() == direct_.get()) return secure_.get();
    return direct_.get();
  }
  /// The backend that takes a relative step: the desktop on screen when it
  /// implements `move_relative`, otherwise the other half. The helper has no
  /// relative API at all, so during a lock screen the step is the SendInput
  /// one's business -- asking the helper first would only cost a round trip.
  input_injector* relative_backend() const {
    input_injector* first = preferred();
    if (first != nullptr && first->relative_motion()) return first;
    input_injector* second = fallback();
    if (second != nullptr && second->relative_motion()) return second;
    return nullptr;
  }
  /// The relative-capable half that was not tried yet.
  input_injector* other_relative(const input_injector* tried) const {
    input_injector* candidates[2] = {direct_.get(), secure_.get()};
    for (input_injector* candidate : candidates) {
      if (candidate != nullptr && candidate != tried &&
          candidate->relative_motion()) {
        return candidate;
      }
    }
    return nullptr;
  }
  /// Runs @p fn on the injector for the desktop on screen, and once more on the
  /// other one when the first answers `unavailable`: a UIPI-blocked SendInput
  /// and a helper pipe that is momentarily gone both look like that.
  template <typename Fn>
  status dispatch(Fn fn) {
    input_injector* first = preferred();
    if (first == nullptr) return status::unavailable;
    const status result = fn(*first);
    if (result == status::unavailable) {
      input_injector* second = fallback();
      if (second != nullptr && second != first) {
        const status retry = fn(*second);
        if (retry != status::unavailable) return retry;
      }
    }
    return result;
  }

  std::unique_ptr<input_injector> direct_;
  std::unique_ptr<input_injector> secure_;
  std::function<bool()> secure_desktop_;
};

}  // namespace molink::platform
