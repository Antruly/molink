// The input proxy that sits in front of two backends on Windows.
//
// Every virtual on `input_injector` has a default, so a proxy that forgets one
// answers for itself instead of for the backend behind it -- and the answer is
// plausible enough to survive review. `relative_motion()` returning the default
// `false` made the welcome say `input_relative: false` on every Windows host,
// which hid the pointer-lock entry in the viewer; `set_lock_state()` returning
// nothing left the CapsLock/NumLock alignment as dead code there. This test
// reaches every method through an `input_injector&`, so the wrapper's own
// defaults are what fail: no backend is reachable without a line in the proxy.
//
// The second half of each case is the routing rule: the desktop on screen wins,
// and the other one answers only when the first says `unavailable`.

#include <iostream>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include "input/input.h"
#include "platform/adaptive_input.h"

namespace {

using molink::input_injector;
using molink::platform::adaptive_input;

int checks = 0;
int failures = 0;

void expect(bool condition, const std::string& what) {
  ++checks;
  if (condition) return;
  ++failures;
  std::cerr << "FAIL: " << what << "\n";
}

/// Stands in for one backend. `relative` is the capability the real SendInput
/// injector has and the helper pipe does not; `works` is what a UIPI-blocked
/// SendInput or a helper that lost its pipe answers instead of `ok`.
class fake_input final : public input_injector {
 public:
  fake_input(std::string name, bool relative, bool works = true)
      : name_(std::move(name)), relative_(relative), works_(works) {}

  bool available() const override { return available_; }
  std::string backend() const override { return name_; }
  const char* note() const override {
    return note_.empty() ? nullptr : note_.c_str();
  }
  void set_display_rect(int x, int y, int width, int height) override {
    rects.emplace_back(x, y);
    rect_sizes.emplace_back(width, height);
  }
  void set_lock_state(int caps, int num) override {
    locks.emplace_back(caps, num);
  }
  status move(double x, double y) override {
    moves.emplace_back(x, y);
    return works_ ? status::ok : status::unavailable;
  }
  status move_relative(double fx, double fy) override {
    relatives.emplace_back(fx, fy);
    if (!relative_) return status::unavailable;
    return works_ ? status::ok : status::unavailable;
  }
  bool relative_motion() const override { return relative_; }
  status button(int button_number, bool down) override {
    buttons.emplace_back(button_number, down);
    return works_ ? status::ok : status::unavailable;
  }
  status wheel(int dx, int dy) override {
    wheels.emplace_back(dx, dy);
    return works_ ? status::ok : status::unavailable;
  }
  status key(const std::string& code, bool down) override {
    keys.emplace_back(code, down);
    return works_ ? status::ok : status::unavailable;
  }
  status text(const std::string& utf8) override {
    texts.push_back(utf8);
    return works_ ? status::ok : status::unavailable;
  }
  void release_all() override { ++releases; }

  void set_available(bool value) { available_ = value; }
  void set_note(std::string note) { note_ = std::move(note); }

  std::vector<std::pair<double, double>> moves;
  std::vector<std::pair<double, double>> relatives;
  std::vector<std::pair<int, int>> rects;
  std::vector<std::pair<int, int>> rect_sizes;
  std::vector<std::pair<int, int>> locks;
  std::vector<std::pair<int, bool>> buttons;
  std::vector<std::pair<int, int>> wheels;
  std::vector<std::pair<std::string, bool>> keys;
  std::vector<std::string> texts;
  int releases = 0;

 private:
  std::string name_;
  bool relative_;
  bool works_;
  bool available_ = true;
  std::string note_;
};

/// One routed pair plus handles on both fakes. Lives for the whole case.
struct pair_fixture {
  pair_fixture(bool direct_relative, bool secure_relative, bool direct_works,
               bool secure_works) {
    auto d = std::make_unique<fake_input>("desktop", direct_relative,
                                          direct_works);
    auto s = std::make_unique<fake_input>("secure-desktop", secure_relative,
                                          secure_works);
    direct_ptr = d.get();
    secure_ptr = s.get();
    // The predicate reads the member, so a case can switch desktops halfway.
    route = std::make_unique<adaptive_input>(
        std::move(d), std::move(s), [this]() { return secure_desktop; });
  }

  input_injector& iface() { return *route; }

  fake_input* direct_ptr = nullptr;
  fake_input* secure_ptr = nullptr;
  bool secure_desktop = false;
  std::unique_ptr<input_injector> route;
};

/// The host's answer to "can this machine take a locked pointer?". The pair
/// has it when either half does, on either desktop: the capability is a
/// property of the machine, not of which desktop happens to be showing.
void test_relative_capability_is_the_pairs() {
  {
    pair_fixture f(/*direct_relative=*/true, /*secure_relative=*/false,
                   /*direct_works=*/true, /*secure_works=*/true);
    f.secure_desktop = false;
    expect(f.iface().relative_motion(), "SendInput half gives the pair relative motion");
    f.secure_desktop = true;
    // The regression: the wrapper used to answer the interface default here.
    expect(f.iface().relative_motion(),
           "the capability survives the switch to the secure desktop");
  }
  {
    pair_fixture f(false, false, true, true);
    f.secure_desktop = false;
    expect(!f.iface().relative_motion(),
           "a host with no relative backend says so");
    f.secure_desktop = true;
    expect(!f.iface().relative_motion(),
           "and keeps saying so on the secure desktop");
  }
  {
    // Neither half exists: the wrapper must not claim a capability from the
    // pair it does not have.
    auto route = std::make_unique<adaptive_input>(
        nullptr, std::unique_ptr<input_injector>(new fake_input("secure", false)),
        []() { return true; });
    input_injector& iface = *route;
    expect(!iface.relative_motion(), "a missing SendInput half is not a capability");
  }
}

/// A locked pointer's step goes to the backend that implements it, not to the
/// desktop that happens to be on screen: the helper has no relative API at all.
void test_relative_step_lands_where_it_is_implemented() {
  pair_fixture f(true, false, true, true);
  f.secure_desktop = true;  // the helper is the one that would inject
  const input_injector::status result = f.iface().move_relative(0.25, -0.5);
  expect(result == input_injector::status::ok, "the step is accepted");
  expect(f.direct_ptr->relatives.size() == 1,
         "the SendInput half takes the step");
  expect(f.direct_ptr->relatives.size() == 1 &&
             f.direct_ptr->relatives[0].first == 0.25 &&
             f.direct_ptr->relatives[0].second == -0.5,
         "the step arrives unscaled");
  expect(f.secure_ptr->relatives.empty(),
         "the helper is not asked for a step it cannot take");

  pair_fixture g(true, false, true, true);
  g.secure_desktop = false;
  expect(g.iface().move_relative(0.125, 0.0) == input_injector::status::ok,
         "the step is accepted on the normal desktop too");
  expect(g.direct_ptr->relatives.size() == 1,
         "and still lands on the SendInput half");
}

/// No backend with a relative API means the viewer must get `unavailable`, not
/// a silent `ok` that moves nothing.
void test_relative_step_without_a_backend() {
  pair_fixture f(false, false, true, true);
  const input_injector::status result = f.iface().move_relative(1.0, 1.0);
  expect(result == input_injector::status::unavailable,
         "a step nobody can take answers unavailable");
  expect(f.direct_ptr->relatives.empty() && f.secure_ptr->relatives.empty(),
         "and reaches neither backend");
}

/// The step still uses the ordinary fallback: a SendInput call that a UIPI
/// window blocks answers unavailable, and the helper is tried once after it.
void test_relative_step_falls_back() {
  pair_fixture f(true, true, /*direct_works=*/false, /*secure_works=*/true);
  f.secure_desktop = false;
  const input_injector::status result = f.iface().move_relative(0.5, 0.5);
  expect(f.direct_ptr->relatives.size() == 1, "the preferred half is tried first");
  expect(f.secure_ptr->relatives.size() == 1, "then the other half once");
  expect(result == input_injector::status::ok, "the retry's answer is returned");
}

/// The lock-key alignment is per backend, and which backend runs changes with
/// the desktop, so both are told -- the wrapper used to tell neither.
void test_lock_state_reaches_both_halves() {
  pair_fixture f(true, false, true, true);
  f.iface().set_lock_state(1, 0);
  expect(f.direct_ptr->locks.size() == 1, "the SendInput half hears the lock state");
  expect(f.secure_ptr->locks.size() == 1, "and so does the helper");
  expect(!f.direct_ptr->locks.empty() && f.direct_ptr->locks[0].first == 1 &&
             f.direct_ptr->locks[0].second == 0,
         "with the caps/num values unchanged");
  f.iface().set_lock_state(-1, 1);
  expect(!f.secure_ptr->locks.empty() && f.secure_ptr->locks.back().first == -1 &&
             f.secure_ptr->locks.back().second == 1,
         "an unknown caps state is passed through as -1");
}

void test_display_rect_reaches_both_halves() {
  pair_fixture f(true, false, true, true);
  f.iface().set_display_rect(100, 200, 1920, 1080);
  expect(f.direct_ptr->rects.size() == 1 && f.secure_ptr->rects.size() == 1,
         "both halves hear the monitor rectangle");
  expect(!f.direct_ptr->rects.empty() && f.direct_ptr->rects[0].first == 100 &&
             f.direct_ptr->rects[0].second == 200,
         "with the origin unchanged");
  expect(!f.secure_ptr->rect_sizes.empty() &&
             f.secure_ptr->rect_sizes[0].first == 1920 &&
             f.secure_ptr->rect_sizes[0].second == 1080,
         "and the size unchanged");
}

/// The note explains why injection may reach nothing, so it has to come from
/// the half that would inject right now.
void test_note_follows_the_desktop() {
  pair_fixture f(true, false, true, true);
  f.direct_ptr->set_note("desktop note");
  f.secure_ptr->set_note("secure note");
  f.secure_desktop = false;
  const char* desktop_note = f.iface().note();
  expect(desktop_note != nullptr && std::string(desktop_note) == "desktop note",
         "the note belongs to the desktop on screen");
  f.secure_desktop = true;
  const char* secure_note = f.iface().note();
  expect(secure_note != nullptr && std::string(secure_note) == "secure note",
         "and changes with it");

  pair_fixture g(true, false, true, true);
  g.direct_ptr->set_note("");
  expect(g.iface().note() == nullptr, "no note is nullptr, not an empty string");
}

/// Absolute input keeps the rule it had: the desktop on screen, then the other
/// one when it answers unavailable.
void test_absolute_input_routing() {
  pair_fixture f(true, false, true, true);
  f.secure_desktop = false;
  expect(f.iface().move(0.1, 0.2) == input_injector::status::ok,
         "the move is accepted on the normal desktop");
  expect(f.direct_ptr->moves.size() == 1 && f.secure_ptr->moves.empty(),
         "the normal desktop injects it");
  f.secure_desktop = true;
  expect(f.iface().button(1, true) == input_injector::status::ok,
         "the click is accepted on the secure desktop");
  expect(f.secure_ptr->buttons.size() == 1, "the helper injects it");
  expect(f.iface().wheel(0, -1) == input_injector::status::ok &&
             f.iface().key("KeyA", true) == input_injector::status::ok &&
             f.iface().text("hi") == input_injector::status::ok,
         "wheel, key and text are accepted");
  expect(f.secure_ptr->wheels.size() == 1 && f.secure_ptr->keys.size() == 1 &&
             f.secure_ptr->texts.size() == 1,
         "and all three land on the desktop on screen");
}

void test_fallback_when_the_desktop_fails() {
  pair_fixture f(true, false, /*direct_works=*/true, /*secure_works=*/false);
  f.secure_desktop = true;
  expect(f.iface().move(0.5, 0.5) == input_injector::status::ok,
         "a dead helper falls through to SendInput");
  expect(f.secure_ptr->moves.size() == 1 && f.direct_ptr->moves.size() == 1,
         "both halves were tried once");
  pair_fixture g(true, false, /*direct_works=*/false, /*secure_works=*/false);
  g.secure_desktop = true;
  expect(g.iface().move(0.5, 0.5) == input_injector::status::unavailable,
         "two dead halves answer unavailable");
}

void test_release_reaches_both_halves() {
  pair_fixture f(true, false, true, true);
  f.iface().release_all();
  expect(f.direct_ptr->releases == 1, "SendInput drops what it holds");
  expect(f.secure_ptr->releases == 1, "the helper drops what it holds too");
}

void test_backend_and_availability() {
  pair_fixture f(true, false, true, true);
  f.secure_desktop = false;
  expect(f.iface().backend() == "desktop", "the backend names the desktop in use");
  f.secure_desktop = true;
  expect(f.iface().backend() == "secure-desktop",
         "and follows the switch");
  expect(f.iface().available(), "one live half is enough");
  f.direct_ptr->set_available(false);
  f.secure_ptr->set_available(false);
  expect(!f.iface().available(), "two dead halves are not available");
}

}  // namespace

int main() {
  test_relative_capability_is_the_pairs();
  test_relative_step_lands_where_it_is_implemented();
  test_relative_step_without_a_backend();
  test_relative_step_falls_back();
  test_lock_state_reaches_both_halves();
  test_display_rect_reaches_both_halves();
  test_note_follows_the_desktop();
  test_absolute_input_routing();
  test_fallback_when_the_desktop_fails();
  test_release_reaches_both_halves();
  test_backend_and_availability();

  if (failures != 0) {
    std::cerr << failures << " of " << checks << " check(s) failed\n";
    return 1;
  }
  std::cout << "adaptive_input: " << checks << " checks, 0 failures\n";
  return 0;
}
