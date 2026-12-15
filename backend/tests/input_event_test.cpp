#include <iostream>
#include <string>
#include <utility>
#include <vector>

#include "input/display_rect.h"
#include "input/input_event.h"
#include "input/key_alias.h"

namespace {

using molink::display_rect_state;
using molink::held_key_state;
using molink::input_event;
using molink::input_injector;
using molink::wheel_accumulator;

class fake_input final : public input_injector {
 public:
  bool available() const override { return true; }
  std::string backend() const override { return "fake"; }
  status move(double nx, double ny) override {
    (void)nx;
    (void)ny;
    return status::ok;
  }
  status move_relative(double fx, double fy) override {
    relative_calls.push_back({fx, fy});
    return status::ok;
  }
  bool relative_motion() const override { return true; }
  status button(int button, bool down) override {
    (void)down;
    return button >= 1 && button <= 5 ? status::ok : status::rejected;
  }
  status wheel(int dx, int dy) override {
    wheel_calls.push_back({dx, dy});
    return status::ok;
  }
  status key(const std::string& code, bool down) override {
    key_calls.push_back({code, down});
    // The host backends canonicalise first; the injector only sees the final
    // spelling. Anything else is an unknown key.
    return code == "MetaLeft" || code == "MetaRight" || code == "KeyR" ||
                   code == "KeyA" || code == "ControlLeft" ||
                   code == "ShiftLeft" || code == "CapsLock" ||
                   code == "NumLock"
               ? status::ok
               : status::rejected;
  }
  status text(const std::string&) override { return status::ok; }
  void release_all() override {}

  void set_lock_state(int caps, int num) override {
    caps_calls.push_back(caps);
    num_calls.push_back(num);
  }

  std::vector<std::pair<int, int>> wheel_calls;
  std::vector<std::pair<double, double>> relative_calls;
  std::vector<std::pair<std::string, bool>> key_calls;
  std::vector<int> caps_calls;
  std::vector<int> num_calls;
};

int failures = 0;

void expect(bool condition, const char* what) {
  if (condition) return;
  std::cerr << "FAIL: " << what << "\n";
  ++failures;
}

void expect_rejected(input_injector& input, const input_event& event,
                     const std::string& expected) {
  std::string err;
  const input_injector::status status =
      molink::inject_input_event(input, event, err);
  expect(status == input_injector::status::rejected, "status is rejected");
  expect(!err.empty(), "rejected input carries a message");
  expect(err == expected, expected.c_str());
}

input_event key_event(const std::string& code, bool down = true) {
  input_event event;
  event.type = input_event::kind::key;
  event.code = code;
  event.down = down;
  return event;
}

input_event wheel_event(double dx, double dy) {
  input_event event;
  event.type = input_event::kind::wheel;
  event.dx = dx;
  event.dy = dy;
  return event;
}

void expect_wheel(const fake_input& input, std::size_t index, int dx, int dy,
                  const char* what) {
  expect(input.wheel_calls.size() > index, what);
  if (input.wheel_calls.size() <= index) return;
  expect(input.wheel_calls[index].first == dx &&
             input.wheel_calls[index].second == dy,
         what);
}

void test_wheel_rounding_without_accumulator() {
  fake_input input;
  std::string err;
  // A fractional notch used to be truncated to zero. It is rounded now: a
  // value below half a notch still emits 0, one above half emits a notch.
  expect(molink::inject_input_event(input, wheel_event(0.0, 0.4), err) ==
             input_injector::status::ok,
         "small wheel delta is accepted");
  expect_wheel(input, 0, 0, 0, "0.4 of a notch rounds to 0");
  expect(molink::inject_input_event(input, wheel_event(0.0, 0.6), err) ==
             input_injector::status::ok,
         "second wheel delta is accepted");
  expect_wheel(input, 1, 0, 1, "0.6 of a notch rounds to 1");
  expect(molink::inject_input_event(input, wheel_event(0.6, -0.6), err) ==
             input_injector::status::ok,
         "horizontal wheel delta is accepted");
  expect_wheel(input, 2, 1, -1, "dx and dy round independently");
}

void test_wheel_fractions_accumulate() {
  fake_input input;
  wheel_accumulator wheel;
  std::string err;
  // Three 40 px events are one 120 px notch. The first two carry the
  // fraction, the third (or the one that crosses half a notch) fires.
  for (int i = 0; i < 2; ++i) {
    expect(molink::inject_input_event(input, wheel_event(0.0, 0.4), err,
                                      nullptr, &wheel) ==
               input_injector::status::ok,
           "fractional wheel event is accepted");
  }
  expect_wheel(input, 0, 0, 0, "0.4 stays a fraction");
  expect_wheel(input, 1, 0, 1, "0.8 rounds to one notch and keeps -0.2");
  expect(molink::inject_input_event(input, wheel_event(0.0, 0.4), err, nullptr,
                                    &wheel) ==
             input_injector::status::ok,
         "third fractional wheel event is accepted");
  expect_wheel(input, 2, 0, 0, "the carried -0.2 leaves no whole notch yet");
  expect(molink::inject_input_event(input, wheel_event(0.0, 0.4), err, nullptr,
                                    &wheel) ==
             input_injector::status::ok,
         "fourth fractional wheel event is accepted");
  expect_wheel(input, 3, 0, 1, "0.6 of a notch fires and carries -0.4");
  expect(molink::inject_input_event(input, wheel_event(0.0, 0.4), err, nullptr,
                                    &wheel) ==
             input_injector::status::ok,
         "fifth fractional wheel event is accepted");
  expect_wheel(input, 4, 0, 0, "the carried -0.4 plus 0.4 is no notch yet");

  // Negative deltas accumulate the same way.
  wheel.reset();
  input.wheel_calls.clear();
  for (int i = 0; i < 2; ++i) {
    molink::inject_input_event(input, wheel_event(0.0, -0.4), err, nullptr,
                               &wheel);
  }
  expect_wheel(input, 1, 0, -1, "negative fractions accumulate too");
}

void test_wheel_accumulator_is_bounded() {
  wheel_accumulator wheel;
  const wheel_accumulator::notches first = wheel.add(100.0, -100.0);
  expect(first.dx == 10 && first.dy == -10,
         "a hostile delta is clamped to the injector's limit");
  const wheel_accumulator::notches second = wheel.add(0.0, 0.0);
  expect(second.dx == 0 && second.dy == 0,
         "the clamp does not leave a debt that keeps scrolling");
}

void test_held_keys_release_only_own_codes() {
  held_key_state keys;
  keys.note("ControlLeft", true, 1000);
  keys.note("KeyA", true, 1000);
  expect(keys.held("ControlLeft"), "a key-down is recorded");
  expect(keys.size() == 2, "both keys are held");
  keys.note("KeyA", false, 1001);
  expect(!keys.held("KeyA") && keys.size() == 1,
         "a key-up removes only that code");
  // A duplicate key-down (auto-repeat) does not duplicate the entry.
  keys.note("ControlLeft", true, 1002);
  expect(keys.size() == 1, "a duplicate key-down keeps one entry");

  const std::vector<input_event> released = keys.release_all();
  expect(released.size() == 1, "release_all emits one key-up");
  if (!released.empty()) {
    expect(released[0].type == input_event::kind::key, "release is a key event");
    expect(released[0].code == "ControlLeft", "release names the held code");
    expect(!released[0].down, "release is a key-up");
  }
  expect(keys.size() == 0, "release_all forgets the held keys");
  expect(keys.release_all().empty(), "a second release_all is empty");
}

void test_held_keys_expire_modifiers_only() {
  held_key_state keys;
  keys.note("ControlLeft", true, 1000);
  keys.note("ShiftLeft", true, 2000);
  keys.note("KeyA", true, 3000);
  constexpr std::uint64_t kTimeout = 360000;

  expect(keys.expire(1000 + kTimeout - 1, kTimeout).empty(),
         "nothing expires one millisecond early");
  auto expired = keys.expire(1000 + kTimeout, kTimeout);
  expect(expired.size() == 1, "the oldest modifier expires");
  if (!expired.empty()) {
    expect(expired[0].code == "ControlLeft" && !expired[0].down,
           "the expired modifier is released");
  }
  expect(keys.held("ShiftLeft"), "a newer modifier stays held");
  expect(keys.held("KeyA"), "a non-modifier is never expired by the scan");

  expired = keys.expire(2000 + kTimeout, kTimeout);
  expect(expired.size() == 1 && expired[0].code == "ShiftLeft",
         "the second modifier expires on its own lease");
  expect(keys.size() == 1, "only the non-modifier remains");
}

void test_held_key_modifier_table() {
  const char* const modifiers[] = {"ShiftLeft", "ShiftRight", "ControlLeft",
                                   "ControlRight", "AltLeft", "AltRight",
                                   "MetaLeft", "MetaRight", "AltGraph"};
  for (const char* code : modifiers) {
    expect(held_key_state::is_modifier(code), code);
  }
  expect(!held_key_state::is_modifier("KeyA"), "letters are not modifiers");
  expect(!held_key_state::is_modifier("CapsLock"),
         "CapsLock is a lock, not a held modifier");
}

void test_display_rect_updates_only_on_change() {
  display_rect_state rect;
  expect(!rect.has_rect(), "no rectangle before the first report");
  expect(rect.update(0, 0, 1920, 1080), "the first rectangle is an update");
  expect(rect.has_rect(), "the first rectangle is remembered");
  expect(!rect.update(0, 0, 1920, 1080), "the same rectangle is not an update");
  expect(rect.update(0, 0, 2560, 1440), "a resolution change is an update");
  expect(rect.current().width == 2560 && rect.current().height == 1440,
         "the new size is remembered");
  expect(rect.update(1920, 0, 1280, 1024),
         "a display switch (origin and size) is an update");
  expect(!rect.update(0, 0, 0, 1080),
         "an empty capture is ignored instead of zeroing the rectangle");
  expect(rect.current().width == 1280,
         "an ignored report keeps the last good rectangle");
}

void test_relative_motion_dispatch() {
  fake_input input;
  std::string err;
  input_event step;
  step.type = input_event::kind::rel;
  step.dx = 0.25;
  step.dy = -0.125;
  step.has_delta = true;
  expect(molink::inject_input_event(input, step, err) ==
             input_injector::status::ok,
         "a relative step is accepted");
  expect(input.relative_calls.size() == 1,
         "a relative step reaches move_relative once");
  if (!input.relative_calls.empty()) {
    expect(input.relative_calls[0].first == 0.25 &&
               input.relative_calls[0].second == -0.125,
           "the step is passed on as the viewer reported it");
  }
  expect(err.empty(), "an accepted step leaves the message empty");

  // A step with no numbers is a validation error, not a jump to (0, 0).
  input_event bare;
  bare.type = input_event::kind::rel;
  expect_rejected(input, bare, "rel needs dx and dy");
  expect(input.relative_calls.size() == 1, "an incomplete step is not injected");
}

void test_relative_scale() {
  using molink::relative_delta;
  using molink::scale_relative;
  // The viewer reports a fraction, the host scales it by its own display, so
  // two machines with different pixel counts move the same visual distance.
  relative_delta step = scale_relative(0.5, 0.25, 1920, 1080);
  expect(step.dx == 960 && step.dy == 270, "half a display is half its pixels");
  step = scale_relative(0.5, 0.25, 3840, 2160);
  expect(step.dx == 1920 && step.dy == 540, "the same fraction on a 4K display");
  step = scale_relative(-0.5, 0.0, 2560, 1440);
  expect(step.dx == -1280 && step.dy == 0, "a step keeps its sign");
  // One event cannot cross thousands of pixels: otherwise a hostile client
  // teleports the host pointer in a single message.
  step = scale_relative(1000.0, -1000.0, 1920, 1080);
  expect(step.dx == 4096 && step.dy == -4096,
         "one step is clamped to 4096 input units");
  step = scale_relative(0.5, 0.5, 0, 0);
  expect(step.dx == 0 && step.dy == 0,
         "an unknown display size yields no motion");
  step = scale_relative(0.0001, 0.0001, 1920, 1080);
  expect(step.dx == 0 && step.dy == 0,
         "a step below one input unit rounds to zero");
}

void test_relative_carry() {
  using molink::relative_carry;
  using molink::relative_delta;
  // A picture drawn three times wider than the host display turns one
  // renderer pixel into a third of a host pixel. Rounding each message on its
  // own leaves the host pointer where it was for the whole gesture; the carry
  // makes the sum the thing that moves it.
  relative_carry carry;
  const int host_w = 1280;
  const int host_h = 800;
  const double third = 1.0 / (3.0 * host_w);
  int total_x = 0;
  for (int i = 0; i < 60; ++i) {
    const relative_delta step = carry.step(third, 0.0, host_w, host_h);
    total_x += step.dx;
    expect(step.dy == 0, "a horizontal step never moves the pointer down");
  }
  expect(total_x >= 19 && total_x <= 21,
         "sixty steps of a third of a pixel are twenty pixels");
  expect(carry.rest_x() > -0.5 && carry.rest_x() < 0.5,
         "the carried rest stays under half a pixel");

  // The same gesture on a host whose display matches the picture: one renderer
  // pixel is one host pixel, and the carry adds nothing to it.
  relative_carry aligned;
  int aligned_x = 0;
  for (int i = 0; i < 10; ++i) {
    aligned_x += aligned.step(1.0 / host_w, 0.0, host_w, host_h).dx;
  }
  expect(aligned_x == 10, "whole pixels pass through untouched");
  expect(std::fabs(aligned.rest_x()) < 1e-9, "a whole step leaves no rest behind");

  // A gesture that stopped mid-pixel leaves its rest behind, and an absolute
  // move drops it: the pointer was placed somewhere, not moved there.
  relative_carry placed;
  expect(placed.step(0.3 / host_w, 0.0, host_w, host_h).dx == 0,
         "a third of a pixel does not move the pointer on its own");
  expect(placed.rest_x() > 0.29 && placed.rest_x() < 0.31,
         "the third of a pixel is kept for the next step");
  expect(placed.step(0.3 / host_w, 0.0, host_w, host_h).dx == 1,
         "two thirds become one pixel");
  placed.reset();
  expect(placed.rest_x() == 0.0, "reset forgets the rest");

  // Direction is not special: a gesture that turns around carries its rest
  // into the other sign instead of dropping it.
  relative_carry turned;
  int moved = 0;
  for (int i = 0; i < 3; ++i) moved += turned.step(0.4 / host_w, 0.0, host_w, host_h).dx;
  for (int i = 0; i < 3; ++i) moved += turned.step(-0.4 / host_w, 0.0, host_w, host_h).dx;
  expect(moved == 0, "turning around returns the pointer to where it started");

  // The clamp covers the rest too: a client cannot buy a larger step by
  // leaving a rest behind first.
  relative_carry clamped;
  clamped.step(-0.6 / host_w, 0.0, host_w, host_h);
  const relative_delta huge = clamped.step(4096.0 / host_w, 0.0, host_w, host_h);
  expect(huge.dx == 4096, "one step never exceeds the clamp");

  // No display size means nothing to scale: no step, and the rest is kept for
  // the message that arrives once the display is known.
  relative_carry unknown;
  unknown.step(0.3 / host_w, 0.0, host_w, host_h);
  const double rest = unknown.rest_x();
  const relative_delta none = unknown.step(1.0, 1.0, 0, 0);
  expect(none.dx == 0 && none.dy == 0, "an unknown display size yields no step");
  expect(unknown.rest_x() == rest, "an unknown display keeps the rest it had");
}

}  // namespace

void test_lock_alignment_table() {
  using molink::lock_alignment;
  using molink::plan_lock_alignment;
  // Equal states need no tap: a lock key is a toggle, and a second tap would
  // undo the alignment.
  lock_alignment plan = plan_lock_alignment(0, 0, 0, 0);
  expect(!plan.caps && !plan.num && !plan.any(), "matching locks need no tap");
  plan = plan_lock_alignment(1, 1, 1, 1);
  expect(!plan.any(), "both locks on and equal need no tap");
  // Either direction is a single tap of that key only.
  plan = plan_lock_alignment(0, 1, 1, 1);
  expect(plan.caps && !plan.num && plan.any(), "CapsLock alone is aligned");
  plan = plan_lock_alignment(1, 0, 1, 1);
  expect(!plan.caps && plan.num && plan.any(), "NumLock alone is aligned");
  // The viewer turns both off: both host keys are tapped, not toggled twice.
  plan = plan_lock_alignment(1, 1, 0, 0);
  expect(plan.caps && plan.num, "both locks are aligned");
  // An unknown side never taps: a viewer that does not report its state must
  // leave the host keyboard exactly as it found it.
  plan = plan_lock_alignment(0, 1, -1, -1);
  expect(!plan.any(), "unknown client state leaves the host alone");
  plan = plan_lock_alignment(1, 1, -1, 0);
  expect(!plan.caps && plan.num, "a known side is still aligned");
  plan = plan_lock_alignment(-1, -1, 0, 1);
  expect(!plan.any(), "unknown host state leaves the host alone");
}

void test_key_event_carries_locks() {
  fake_input input;
  std::string err;
  input_event plain = key_event("KeyA");
  expect(molink::inject_input_event(input, plain, err) ==
             input_injector::status::ok,
         "a key without lock fields is accepted");
  expect(input.caps_calls.empty() && input.num_calls.empty(),
         "a key without lock fields does not touch the host locks");

  input_event locked = key_event("KeyA");
  locked.caps = 1;
  locked.num = 0;
  expect(molink::inject_input_event(input, locked, err) ==
             input_injector::status::ok,
         "a key with lock fields is accepted");
  expect(input.caps_calls.size() == 1 && input.caps_calls[0] == 1,
         "the viewer's CapsLock reaches the injector");
  expect(input.num_calls.size() == 1 && input.num_calls[0] == 0,
         "the viewer's NumLock reaches the injector");
  expect(input.key_calls.size() == 2, "the key itself is still injected");

  // Only a key can report the lock state; a move must not.
  input_event move_event;
  move_event.type = input_event::kind::move;
  move_event.x = 0.5;
  move_event.y = 0.5;
  move_event.has_xy = true;
  move_event.caps = 0;
  expect(molink::inject_input_event(input, move_event, err) ==
             input_injector::status::ok,
         "a move is accepted");
  expect(input.caps_calls.size() == 1, "a move does not align the locks");
}

void test_lock_key_press_is_not_aligned_first() {
  // The viewer pressing CapsLock is the instruction itself. Aligning the host
  // first and then injecting the toggle flips it twice, so the host ends
  // opposite to the keyboard the user is typing on. The pressed lock is left
  // to the key; the other one is still aligned.
  fake_input input;
  std::string err;
  input_event caps = key_event("CapsLock");
  caps.caps = 1;
  caps.num = 0;
  expect(molink::inject_input_event(input, caps, err) ==
             input_injector::status::ok,
         "a CapsLock press carrying lock state is accepted");
  expect(input.caps_calls.size() == 1 && input.caps_calls[0] == -1,
         "the pressed CapsLock is not aligned before injection");
  expect(input.num_calls.size() == 1 && input.num_calls[0] == 0,
         "the other lock is still aligned by the same event");

  input_event numpad_lock = key_event("NumLock");
  numpad_lock.caps = -1;
  numpad_lock.num = 1;
  expect(molink::inject_input_event(input, numpad_lock, err) ==
             input_injector::status::ok,
         "a NumLock press carrying lock state is accepted");
  expect(input.caps_calls.size() == 1 && input.num_calls.size() == 1,
         "a NumLock press with nothing else to align taps no lock first");

  // The key-up of the same lock carries no state from the Web client, and a
  // state-carrying key-up must not align either: the lock already moved.
  input_event caps_up = key_event("CapsLock", false);
  caps_up.caps = 1;
  expect(molink::inject_input_event(input, caps_up, err) ==
             input_injector::status::ok,
         "a CapsLock release is accepted");
  expect(input.caps_calls.size() == 2 && input.caps_calls[1] == 1 &&
             input.num_calls[1] == -1,
         "a release does not suppress the reported CapsLock");

  // An ordinary key keeps the old behaviour: state first, then the key.
  input_event letter = key_event("KeyA");
  letter.caps = 0;
  letter.num = 1;
  expect(molink::inject_input_event(input, letter, err) ==
             input_injector::status::ok,
         "a letter with lock state is accepted");
  expect(input.caps_calls.size() == 3 && input.caps_calls[2] == 0 &&
             input.num_calls[2] == 1,
         "a non-lock key still aligns both locks first");
}

int main() {
  fake_input input;

  // An unknown code names the key, not just "bad_input".
  expect_rejected(input, key_event("BogusKey"), "unknown key code: BogusKey");

  // Missing code is a validation error with its own message.
  expect_rejected(input, key_event(""), "key needs a code");

  // Rejections from the platform layer get a non-empty fallback too.
  input_event bad_button;
  bad_button.type = input_event::kind::button;
  bad_button.has_button = true;
  bad_button.button = 99;
  expect_rejected(input, bad_button, "unknown mouse button: 99");

  input_event empty_text;
  empty_text.type = input_event::kind::text;
  expect_rejected(input, empty_text, "text must be 1..4096 bytes");

  input_event unknown_kind;
  unknown_kind.type = input_event::kind::unknown;
  unknown_kind.kind_name = "teleport";
  expect_rejected(input, unknown_kind, "unknown input event kind: teleport");

  // Side buttons map through the same validation: 4/5 are accepted now.
  input_event back_button;
  back_button.type = input_event::kind::button;
  back_button.has_button = true;
  back_button.button = 4;
  std::string err;
  expect(molink::inject_input_event(input, back_button, err) ==
             input_injector::status::ok,
         "button 4 (back) is accepted");
  back_button.button = 5;
  expect(molink::inject_input_event(input, back_button, err) ==
             input_injector::status::ok,
         "button 5 (forward) is accepted");

  test_wheel_rounding_without_accumulator();
  test_wheel_fractions_accumulate();
  test_wheel_accumulator_is_bounded();
  test_held_keys_release_only_own_codes();
  test_held_keys_expire_modifiers_only();
  test_held_key_modifier_table();
  test_display_rect_updates_only_on_change();
  test_relative_motion_dispatch();
  test_relative_scale();
  test_relative_carry();
  test_lock_alignment_table();
  test_key_event_carries_locks();
  test_lock_key_press_is_not_aligned_first();

  // The alias table the old clients rely on.
  expect(molink::canonical_key_code("OSLeft") == "MetaLeft", "OSLeft alias");
  expect(molink::canonical_key_code("OSRight") == "MetaRight", "OSRight alias");
  expect(molink::canonical_key_code("Win") == "MetaLeft", "Win alias");
  expect(molink::canonical_key_code("Super") == "MetaLeft", "Super alias");
  expect(molink::canonical_key_code("超") == "MetaLeft", "CJK alias");
  expect(molink::canonical_key_code("r") == "KeyR", "lowercase letter alias");
  expect(molink::canonical_key_code("7") == "Digit7", "digit alias");
  expect(molink::canonical_key_code("KeyR") == "KeyR", "canonical passes");
  expect(molink::canonical_key_code("Launch5") == "Launch5", "unknown passes");

  input_event meta = key_event(molink::canonical_key_code("OSLeft"));
  expect(molink::inject_input_event(input, meta, err) ==
             input_injector::status::ok,
         "canonical MetaLeft is accepted");
  expect(err.empty(), "accepted input leaves the message empty");

  if (failures != 0) {
    std::cerr << failures << " failure(s)\n";
    return 1;
  }
  std::cout << "input_event: all checks passed\n";
  return 0;
}
