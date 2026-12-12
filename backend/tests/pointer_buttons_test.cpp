// Drag ownership tests: which held button decides the motion event class.
// Platform-neutral on purpose — the macOS injector asks this header on every
// motion, and the rule has to be wrong here before it can be wrong on a Mac.
#include <cstdio>
#include <string>

#include "input/pointer_buttons.h"

namespace {

using molink::pointer_buttons;

int g_failures = 0;
int g_checks = 0;

void expect(bool ok, const std::string& what) {
  ++g_checks;
  if (!ok) {
    ++g_failures;
    std::fprintf(stderr, "FAIL: %s\n", what.c_str());
  }
}

void test_idle_is_not_a_drag() {
  pointer_buttons buttons;
  expect(buttons.drag_button() == 0, "no button down means no drag owner");
  expect(buttons.size() == 0, "fresh state holds nothing");
  expect(!buttons.held(1), "fresh state does not hold the left button");
}

void test_single_button_owns_the_drag() {
  pointer_buttons buttons;
  buttons.press(1);
  expect(buttons.drag_button() == 1, "left button owns the drag");
  expect(buttons.size() == 1, "one press holds one button");
  buttons.release(1);
  expect(buttons.drag_button() == 0, "released left button ends the drag");
  expect(buttons.size() == 0, "released button is gone");
}

void test_first_press_keeps_the_gesture() {
  pointer_buttons buttons;
  buttons.press(3);
  buttons.press(1);
  expect(buttons.drag_button() == 3,
         "the button that started the drag keeps owning it");
  expect(buttons.size() == 2, "both buttons are held");

  // Releasing the second button must not hand the gesture to the first one:
  // macOS would then post a left-drag class for a right-button gesture.
  buttons.release(1);
  expect(buttons.drag_button() == 3, "release of a later button changes nothing");
}

void test_release_of_owner_hands_over_to_the_next_held_button() {
  pointer_buttons buttons;
  buttons.press(1);
  buttons.press(3);
  buttons.release(1);
  expect(buttons.drag_button() == 3,
         "the remaining held button takes over the gesture");
}

void test_duplicate_press_and_unknown_release() {
  pointer_buttons buttons;
  buttons.press(2);
  buttons.press(2);
  expect(buttons.size() == 1, "auto-repeat of a held button is ignored");
  buttons.release(4);
  expect(buttons.drag_button() == 2, "releasing a button that is not held is a no-op");
  buttons.release(2);
  expect(buttons.drag_button() == 0, "middle button release clears the drag");
}

void test_side_buttons_are_their_own_owner() {
  pointer_buttons buttons;
  buttons.press(4);
  expect(buttons.drag_button() == 4, "side button 4 owns the drag");
  buttons.press(5);
  expect(buttons.drag_button() == 4, "side button 5 does not steal the drag");
  const std::vector<int> order = buttons.held_in_order();
  expect(order.size() == 2 && order[0] == 4 && order[1] == 5,
         "held order is the press order");
  buttons.clear();
  expect(buttons.drag_button() == 0, "clear drops every button");
}

}  // namespace

int main() {
  test_idle_is_not_a_drag();
  test_single_button_owns_the_drag();
  test_first_press_keeps_the_gesture();
  test_release_of_owner_hands_over_to_the_next_held_button();
  test_duplicate_press_and_unknown_release();
  test_side_buttons_are_their_own_owner();

  if (g_failures != 0) {
    std::fprintf(stderr, "pointer_buttons: %d of %d checks failed\n", g_failures,
                 g_checks);
    return 1;
  }
  std::printf("pointer_buttons: %d checks passed\n", g_checks);
  return 0;
}
