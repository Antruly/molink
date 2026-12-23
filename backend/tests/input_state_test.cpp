// Keyboard translation and pressed-key state, driven without Win32 so it
// runs on Linux next to the other protocol tests. The Windows shell compiles
// the same input_state.cpp.
//
// The input is a physical scan code, not a virtual key: lParam bits 16-23 are
// the position Windows reports for the key, and they do not change when the
// desktop layout changes. The VK is passed only for keys with no portable
// scan code and for the compatibility path.
#include <cstdio>
#include <string>
#include <vector>

#include "input_state.h"

namespace {

using namespace molink::input;

int checks = 0;
int failures = 0;

void expect(bool value, const char* description) {
  ++checks;
  if (value) return;
  ++failures;
  std::fprintf(stderr, "FAIL: %s\n", description);
}

void expect_eq(const std::string& actual, const std::string& expected,
               const char* description) {
  ++checks;
  if (actual == expected) return;
  ++failures;
  std::fprintf(stderr, "FAIL: %s\n  expected: %s\n  actual:   %s\n",
               description, expected.c_str(), actual.c_str());
}

void expect_events(const std::vector<key_event>& events,
                   const std::vector<std::pair<std::string, bool>>& expected,
                   const char* description) {
  ++checks;
  if (events.size() != expected.size()) {
    ++failures;
    std::fprintf(stderr, "FAIL: %s (expected %zu events, got %zu)\n",
                 description, expected.size(), events.size());
    return;
  }
  for (std::size_t i = 0; i < expected.size(); ++i) {
    if (events[i].code == expected[i].first &&
        events[i].down == expected[i].second) {
      continue;
    }
    ++failures;
    std::fprintf(stderr,
                 "FAIL: %s at event %zu: expected %s %s, got %s %s\n",
                 description, i, expected[i].first.c_str(),
                 expected[i].second ? "down" : "up", events[i].code.c_str(),
                 events[i].down ? "down" : "up");
    return;
  }
}

void expect_code(int scan, bool extended, bool numlock_on, const char* expected,
                 const char* description) {
  expect_eq(key_code(scan, extended, numlock_on), expected, description);
}

void expect_code_vk(int scan, bool extended, bool numlock_on, int vk,
                    const char* expected, const char* description) {
  expect_eq(key_code(scan, extended, numlock_on, vk), expected, description);
}

void test_repeat_keydown_is_dropped() {
  key_state state;
  expect_events(state.key(0x1E /* A */, false, true, false, true),
                {{"KeyA", true}}, "the first key-down is sent");
  expect(state.held("KeyA"), "the held set names the pressed code");
  expect_events(state.key(0x1E, false, true, true, true), {},
                "an auto-repeat key-down is dropped");
  expect_events(state.key(0x1E, false, true, false, true), {},
                "a duplicate non-repeat key-down is dropped");
  expect(state.held_count() == 1, "the key stays held exactly once");
  expect_events(state.key(0x1E, false, true, false, false),
                {{"KeyA", false}}, "the key-up is sent");
  expect(!state.held("KeyA"), "the key-up removes the code");
  expect(state.held_count() == 0, "the key-up clears the held state");
}

void test_unmapped_key_is_dropped() {
  key_state state;
  expect_events(state.key(0xFE, false, true, false, true), {},
                "an unmapped scan code with no VK sends nothing");
  expect(state.held_count() == 0, "an unmapped key is not tracked");
}

void test_unrecorded_key_up_is_still_sent() {
  key_state state;
  expect_events(state.key(0x2E /* C */, false, true, false, false),
                {{"KeyC", false}},
                "a key-up for an untracked code still releases the host");
  expect(state.held_count() == 0, "an untracked key-up records nothing");
}

void test_release_all_releases_every_held_key() {
  key_state state;
  state.key(0x1E /* A */, false, true, false, true);
  state.key(scan::K_LSHIFT, false, true, false, true);
  state.key(0x2E /* C */, false, true, false, true);
  expect(state.held_count() == 3, "three keys are held");
  // Newest first: C, Shift, A.
  expect_events(state.release_all(),
                {{"KeyC", false}, {"ShiftLeft", false}, {"KeyA", false}},
                "release_all sends a key-up for every held key");
  expect(state.held_count() == 0, "release_all forgets the held keys");
  expect_events(state.release_all(), {},
                "a second release_all has nothing to send");

  // A release must remove exactly the keys it emitted, not the whole set by
  // accident: press again and forget without events.
  state.key(0x20 /* D */, false, true, false, true);
  state.forget();
  expect(state.held_count() == 0, "forget drops the held state silently");
  expect_events(state.release_all(), {},
                "forgotten keys are not released twice");
}

void test_numpad_is_physical_regardless_of_numlock() {
  // The scan code is the same with NumLock on and off; only the VK Windows
  // derives from it changes. Naming the key by position is what keeps the
  // host's NumLock compensation working.
  struct item {
    int scan;
    const char* expected;
  };
  const item digits[] = {
      {scan::K_NUMPAD0, "Numpad0"}, {scan::K_NUMPAD1, "Numpad1"},
      {scan::K_NUMPAD2, "Numpad2"}, {scan::K_NUMPAD3, "Numpad3"},
      {scan::K_NUMPAD4, "Numpad4"}, {scan::K_NUMPAD5, "Numpad5"},
      {scan::K_NUMPAD6, "Numpad6"}, {scan::K_NUMPAD7, "Numpad7"},
      {scan::K_NUMPAD8, "Numpad8"}, {scan::K_NUMPAD9, "Numpad9"},
      {scan::K_DECIMAL, "NumpadDecimal"},
  };
  for (const item& entry : digits) {
    expect_code(entry.scan, false, true, entry.expected,
                "NumLock on sends the keypad code");
    expect_code(entry.scan, false, false, entry.expected,
                "NumLock off still sends the same keypad code");
  }

  // Operators do not change with NumLock; Divide, Return and Enter carry the
  // extended bit from the keypad.
  expect_code(scan::K_MULTIPLY, false, true, "NumpadMultiply", "keypad *");
  expect_code(scan::K_MULTIPLY, false, false, "NumpadMultiply", "keypad *");
  expect_code(scan::K_ADD, false, true, "NumpadAdd", "keypad +");
  expect_code(scan::K_SUBTRACT, false, true, "NumpadSubtract", "keypad -");
  expect_code(scan::K_DIVIDE, true, true, "NumpadDivide", "keypad /");
  expect_code(scan::K_DIVIDE, true, false, "NumpadDivide", "keypad /");
  expect_code(scan::K_RETURN, true, true, "NumpadEnter", "keypad Enter");
  expect_code(scan::K_RETURN, true, false, "NumpadEnter", "keypad Enter");
  expect_code(scan::K_RETURN, false, true, "Enter", "main Enter");
  expect_code(scan::K_RETURN, false, false, "Enter", "main Enter");
  // The Brazilian keypad comma and the JIS keypad equal share a position;
  // the VK selects which one this keyboard reported.
  expect_code_vk(scan::K_SEPARATOR, false, true, vk::K_SEPARATOR,
                 "NumpadComma", "keypad comma");
  expect_code_vk(scan::K_SEPARATOR, false, true, vk::K_OEM_NEC_EQUAL,
                 "NumpadEqual", "keypad equal");

  // The real navigation/editing cluster keeps its own codes: those keys are
  // extended, which is exactly what distinguishes them from the keypad.
  expect_code(scan::K_HOME, true, true, "Home", "navigation Home");
  expect_code(scan::K_DELETE, true, true, "Delete", "navigation Delete");
  expect_code(scan::K_INSERT, true, true, "Insert", "navigation Insert");
  expect_code(scan::K_LEFT, true, false, "ArrowLeft", "navigation Left");
  // A standalone Clear key has no portable scan code; the keypad 5 position
  // is Numpad5, so only the VK fallback can name Clear (the standalone key
  // reports the extended bit).
  expect_code_vk(0, true, true, vk::K_CLEAR, "Clear",
                 "the standalone Clear key");
}

void test_named_keys_match_the_web_table() {
  expect_code(scan::K_APPS, true, true, "ContextMenu", "ContextMenu");
  expect_code_vk(0, false, true, vk::K_HELP, "Help", "Help");
  expect_code_vk(0, false, true, vk::K_SELECT, "Select", "Select");
  expect_code_vk(0, false, true, vk::K_EXECUTE, "Execute", "Execute");
  expect_code_vk(0, false, true, vk::K_CANCEL, "Cancel", "Cancel");
  expect_code(scan::K_SLEEP, true, true, "Sleep", "Sleep");
  expect_code(scan::K_BROWSER_BACK, true, true, "BrowserBack",
              "BrowserBack");
  expect_code(scan::K_BROWSER_HOME, true, true, "BrowserHome",
              "BrowserHome");
  expect_code(scan::K_VOLUME_MUTE, true, true, "AudioVolumeMute",
              "AudioVolumeMute");
  expect_code(scan::K_VOLUME_UP, true, true, "AudioVolumeUp",
              "AudioVolumeUp");
  expect_code(scan::K_MEDIA_PLAY_PAUSE, true, true, "MediaPlayPause",
              "MediaPlayPause");
  expect_code(scan::K_MEDIA_PREV_TRACK, true, true, "MediaTrackPrevious",
              "MediaTrackPrevious");
  expect_code(scan::K_LAUNCH_MAIL, true, true, "LaunchMail", "LaunchMail");
  expect_code(scan::K_LAUNCH_APP2, true, true, "LaunchApp2", "LaunchApp2");
  expect_code_vk(0, false, true, vk::K_CONVERT, "Convert", "IME Convert");
  expect_code_vk(0, false, true, vk::K_NONCONVERT, "NonConvert",
                 "IME NonConvert");
  expect_code_vk(0, false, true, vk::K_KANA, "KanaMode", "IME Kana/Hangul");
  expect_code_vk(0, false, true, vk::K_HANJA, "HanjaMode",
                 "IME Hanja/Kanji");
  expect_code(scan::K_OEM_102, false, true, "IntlBackslash",
              "IntlBackslash");
  expect_code(scan::K_OEM_3, false, true, "Backquote", "Backquote");

  // Generic modifier messages use the extended bit for the right-hand side.
  expect_code(scan::K_LCONTROL, false, true, "ControlLeft", "left Control");
  expect_code(scan::K_LCONTROL, true, true, "ControlRight", "right Control");
  expect_code(scan::K_LMENU, false, true, "AltLeft", "left Alt");
  expect_code(scan::K_LMENU, true, true, "AltRight", "right Alt");
  expect_code(scan::K_LWIN, true, true, "MetaLeft", "left Win");
  expect_code(scan::K_RWIN, true, true, "MetaRight", "right Win");
}

void test_layout_independence() {
  // The client's physical Y is scan 0x15 on a US, German or French keyboard.
  // A German host types 'z' there; that is the layout doing its job, not the
  // key moving.
  expect_code(0x15 /* Y position */, false, true, "KeyY",
              "the Y position is KeyY on a US client");
  expect_code(0x15, false, false, "KeyY",
              "the Y position is KeyY on a German client too");
  expect_code(0x2C /* Z position */, false, true, "KeyZ",
              "the Z position is KeyZ regardless of layout");
  // Pause and NumLock share a position; the VK tells them apart.
  expect_code_vk(scan::K_PAUSE, false, true, vk::K_PAUSE, "Pause",
                 "Pause is distinguished from NumLock by its VK");
  expect_code(scan::K_PAUSE, false, true, "NumLock", "the NumLock position");
}

void test_combo_entries_match_the_web_order() {
  // The same twelve entries, order, display names, key sequences and
  // confirmation flag as frontend/src/lib/key-combos.ts KEY_COMBOS.
  struct combo_spec {
    const char* id;
    const char* display;
    std::size_t key_count;
    const char* keys[3];
    const char* confirm_key;
  };
  const combo_spec expected[] = {
      {"win", "Win", 1, {"MetaLeft", nullptr, nullptr}, nullptr},
      {"win-r", "Win+R", 2, {"MetaLeft", "KeyR", nullptr}, nullptr},
      {"win-e", "Win+E", 2, {"MetaLeft", "KeyE", nullptr}, nullptr},
      {"win-d", "Win+D", 2, {"MetaLeft", "KeyD", nullptr}, nullptr},
      {"win-tab", "Win+Tab", 2, {"MetaLeft", "Tab", nullptr}, nullptr},
      {"win-l", "Win+L", 2, {"MetaLeft", "KeyL", nullptr},
       "session.comboLockConfirm"},
      {"alt-tab", "Alt+Tab", 2, {"AltLeft", "Tab", nullptr}, nullptr},
      {"alt-f4", "Alt+F4", 2, {"AltLeft", "F4", nullptr}, nullptr},
      {"ctrl-esc", "Ctrl+Esc", 2, {"ControlLeft", "Escape", nullptr}, nullptr},
      {"ctrl-shift-esc", "Ctrl+Shift+Esc", 3,
       {"ControlLeft", "ShiftLeft", "Escape"}, nullptr},
      {"win-shift-s", "Win+Shift+S", 3,
       {"MetaLeft", "ShiftLeft", "KeyS"}, nullptr},
      {"print-screen", "PrintScreen", 1, {"PrintScreen", nullptr, nullptr},
       nullptr},
  };
  expect(combo_count() == sizeof(expected) / sizeof(expected[0]),
         "the native menu has the twelve Web shortcuts");
  for (std::size_t i = 0; i < combo_count() && i < 12; ++i) {
    const key_combo& combo = combos()[i];
    expect_eq(combo.id, expected[i].id, "combo id and order");
    expect_eq(combo.display, expected[i].display, "combo display name");
    expect(combo.key_count == expected[i].key_count, "combo key count");
    for (std::size_t k = 0; k < combo.key_count; ++k) {
      expect_eq(combo.keys[k], expected[i].keys[k], "combo key sequence");
    }
    if (expected[i].confirm_key == nullptr) {
      expect(combo.confirm_key == nullptr,
             "only Win+L asks for confirmation");
    } else {
      expect_eq(combo.confirm_key, expected[i].confirm_key,
                "Win+L carries the Web confirmKey");
    }
  }
  expect(find_combo("ctrl-shift-esc") != nullptr, "combo lookup by id");
  expect(find_combo("win-l") != nullptr, "Win+L is in the native menu");
  expect(find_combo("win") != nullptr, "the bare Win key is in the menu");
  expect(find_combo("unknown") == nullptr, "unknown combo id returns null");
}

void test_combo_injection_order() {
  key_state state;
  const key_combo* combo = find_combo("ctrl-shift-esc");
  expect(combo != nullptr, "Ctrl+Shift+Esc exists");
  if (combo == nullptr) return;
  expect_events(state.combo(*combo),
                {{"ControlLeft", true},
                 {"ShiftLeft", true},
                 {"Escape", true},
                 {"Escape", false},
                 {"ShiftLeft", false},
                 {"ControlLeft", false}},
                "modifiers down, main key down/up, modifiers reversed");
  expect(state.held_count() == 0, "a combo leaves no key held");

  const key_combo* win_r = find_combo("win-r");
  expect(win_r != nullptr, "Win+R exists");
  if (win_r == nullptr) return;
  expect_events(state.combo(*win_r),
                {{"MetaLeft", true},
                 {"KeyR", true},
                 {"KeyR", false},
                 {"MetaLeft", false}},
                "Win+R is MetaLeft down, R down/up, MetaLeft up");
  expect(state.held_count() == 0, "Win+R leaves no key held");

  // The single-key shortcut is down then up, and releasing afterwards does
  // not emit a second key-up for it.
  const key_combo* print = find_combo("print-screen");
  expect(print != nullptr, "PrintScreen exists");
  if (print == nullptr) return;
  expect_events(state.combo(*print),
                {{"PrintScreen", true}, {"PrintScreen", false}},
                "PrintScreen is one down/up pair");
  expect_events(state.release_all(), {},
                "a finished combo is not released twice");

  // The bare Win key and Win+L follow the same keySequence() rule.
  const key_combo* win = find_combo("win");
  expect(win != nullptr, "Win exists");
  if (win == nullptr) return;
  expect_events(state.combo(*win),
                {{"MetaLeft", true}, {"MetaLeft", false}},
                "Win is MetaLeft down then up");
  const key_combo* win_l = find_combo("win-l");
  expect(win_l != nullptr, "Win+L exists");
  if (win_l == nullptr) return;
  expect_events(state.combo(*win_l),
                {{"MetaLeft", true},
                 {"KeyL", true},
                 {"KeyL", false},
                 {"MetaLeft", false}},
                "Win+L is MetaLeft down, L down/up, MetaLeft up");
  expect(state.held_count() == 0, "Win+L leaves no key held");
}

void test_scan_table_matches_the_web_codes() {
  // Letters and digits follow the physical scan positions, not the layout.
  struct scan_name {
    int scan;
    const char* code;
  };
  const scan_name digit_row[] = {
      {0x02, "Digit1"}, {0x03, "Digit2"}, {0x04, "Digit3"}, {0x05, "Digit4"},
      {0x06, "Digit5"}, {0x07, "Digit6"}, {0x08, "Digit7"}, {0x09, "Digit8"},
      {0x0A, "Digit9"}, {0x0B, "Digit0"},
  };
  for (const scan_name& entry : digit_row) {
    expect_code(entry.scan, false, true, entry.code, "digit row by scan");
    expect_code(entry.scan, false, false, entry.code,
                "digit row ignores NumLock");
  }
  const scan_name top_row[] = {
      {0x10, "KeyQ"}, {0x11, "KeyW"}, {0x12, "KeyE"}, {0x13, "KeyR"},
      {0x14, "KeyT"}, {0x15, "KeyY"}, {0x16, "KeyU"}, {0x17, "KeyI"},
      {0x18, "KeyO"}, {0x19, "KeyP"},
  };
  for (const scan_name& entry : top_row) {
    expect_code(entry.scan, false, true, entry.code, "top row by scan");
  }
  const scan_name home_row[] = {
      {0x1E, "KeyA"}, {0x1F, "KeyS"}, {0x20, "KeyD"}, {0x21, "KeyF"},
      {0x22, "KeyG"}, {0x23, "KeyH"}, {0x24, "KeyJ"}, {0x25, "KeyK"},
      {0x26, "KeyL"},
  };
  for (const scan_name& entry : home_row) {
    expect_code(entry.scan, false, true, entry.code, "home row by scan");
  }
  const scan_name bottom_row[] = {
      {0x2C, "KeyZ"}, {0x2D, "KeyX"}, {0x2E, "KeyC"}, {0x2F, "KeyV"},
      {0x30, "KeyB"}, {0x31, "KeyN"}, {0x32, "KeyM"},
  };
  for (const scan_name& entry : bottom_row) {
    expect_code(entry.scan, false, true, entry.code, "bottom row by scan");
  }

  // Punctuation and named keys from key-code.ts.
  const scan_name named[] = {
      {0x01, "Escape"},       {0x0C, "Minus"},
      {0x0D, "Equal"},        {0x0E, "Backspace"},
      {0x0F, "Tab"},          {0x1A, "BracketLeft"},
      {0x1B, "BracketRight"}, {0x27, "Semicolon"},
      {0x28, "Quote"},        {0x29, "Backquote"},
      {0x2B, "Backslash"},    {0x33, "Comma"},
      {0x34, "Period"},       {0x35, "Slash"},
      {0x39, "Space"},        {0x3A, "CapsLock"},
      {0x3B, "F1"},           {0x44, "F10"},
      {0x57, "F11"},          {0x58, "F12"},
      {0x64, "F13"},          {0x76, "F24"},
  };
  for (const scan_name& entry : named) {
    expect_code(entry.scan, false, true, entry.code, "named key by scan");
  }
  expect_code(0x56, false, true, "IntlBackslash", "IntlBackslash");
  expect_code(0x73, false, true, "IntlRo", "IntlRo");
  expect_code(0x7D, false, true, "IntlYen", "IntlYen");
  expect_code(scan::K_LWIN, true, true, "MetaLeft", "left Win extended");
  expect_code(scan::K_RWIN, true, true, "MetaRight", "right Win extended");
  expect_code(scan::K_APPS, true, true, "ContextMenu", "ContextMenu key");
  expect_code(scan::K_RSHIFT, false, true, "ShiftRight", "right Shift");

  // Extended navigation/editing cluster stays distinct from the keypad.
  const scan_name extended_keys[] = {
      {scan::K_INSERT, "Insert"},     {scan::K_DELETE, "Delete"},
      {scan::K_HOME, "Home"},         {scan::K_END, "End"},
      {scan::K_PRIOR, "PageUp"},      {scan::K_NEXT, "PageDown"},
      {scan::K_LEFT, "ArrowLeft"},    {scan::K_RIGHT, "ArrowRight"},
      {scan::K_UP, "ArrowUp"},        {scan::K_DOWN, "ArrowDown"},
      {scan::K_RETURN, "NumpadEnter"},
  };
  for (const scan_name& entry : extended_keys) {
    expect_code(entry.scan, true, true, entry.code, "extended key by scan");
  }
  expect_code(scan::K_MULTIPLY, true, true, "PrintScreen",
              "PrintScreen is E0 37");
  expect_code(scan::K_DIVIDE, true, true, "NumpadDivide",
              "keypad divide is E0 35");

  // Media, browser, launch, power and IME names from key-code.ts.
  const scan_name media[] = {
      {scan::K_VOLUME_MUTE, "AudioVolumeMute"},
      {scan::K_VOLUME_DOWN, "AudioVolumeDown"},
      {scan::K_VOLUME_UP, "AudioVolumeUp"},
      {scan::K_MEDIA_PREV_TRACK, "MediaTrackPrevious"},
      {scan::K_MEDIA_NEXT_TRACK, "MediaTrackNext"},
      {scan::K_MEDIA_STOP, "MediaStop"},
      {scan::K_MEDIA_PLAY_PAUSE, "MediaPlayPause"},
      {scan::K_BROWSER_BACK, "BrowserBack"},
      {scan::K_BROWSER_FORWARD, "BrowserForward"},
      {scan::K_BROWSER_REFRESH, "BrowserRefresh"},
      {scan::K_BROWSER_STOP, "BrowserStop"},
      {scan::K_BROWSER_SEARCH, "BrowserSearch"},
      {scan::K_BROWSER_FAVORITES, "BrowserFavorites"},
      {scan::K_BROWSER_HOME, "BrowserHome"},
      {scan::K_LAUNCH_MAIL, "LaunchMail"},
      {scan::K_LAUNCH_APP1, "LaunchApp1"},
      {scan::K_LAUNCH_APP2, "LaunchApp2"},
      {0x5E, "Power"},
      {scan::K_SLEEP, "Sleep"},
      {0x63, "WakeUp"},
  };
  for (const scan_name& entry : media) {
    expect_code(entry.scan, true, true, entry.code,
                "media/browser key by extended scan");
    expect_code(entry.scan, true, false, entry.code,
                "media/browser key ignores NumLock");
  }
  expect_code_vk(0, false, true, vk::K_CONVERT, "Convert", "IME Convert");
  expect_code_vk(0, false, true, vk::K_NONCONVERT, "NonConvert",
                 "IME NonConvert");
  expect_code_vk(0, false, true, vk::K_KANA, "KanaMode", "IME Kana");
  expect_code_vk(0, false, true, vk::K_HANJA, "HanjaMode", "IME Hanja");
  expect_code_vk(0, false, true, vk::K_HELP, "Help", "Help");
  expect_code_vk(0, false, true, vk::K_SELECT, "Select", "Select");
  expect_code_vk(0, false, true, vk::K_EXECUTE, "Execute", "Execute");
  expect_code_vk(0, false, true, vk::K_CANCEL, "Cancel", "Cancel");
  expect_code_vk(0, true, true, vk::K_CLEAR, "Clear", "Clear");
  expect_code_vk(scan::K_PAUSE, false, true, vk::K_PAUSE, "Pause", "Pause");
  // Codes outside the DOM set stay unmapped instead of guessed.
  expect_code(0, false, true, "", "unknown scan and no VK is dropped");
  expect_code_vk(0, false, true, 0xFF, "", "unknown VK is dropped");
  expect_code_vk(0, false, true, 0x88, "", "F25 is outside the DOM set");
}

void test_numlock_off_vk_cluster_is_compensated() {
  // With NumLock off Windows reports the keypad positions as editing and
  // navigation virtual keys. The scan path already recognizes the physical
  // keypad; the no-scan fallback must do the same, and the real navigation
  // cluster carries the extended bit.
  struct cluster_item {
    int vk;
    const char* keypad;
    const char* navigation;
  };
  const cluster_item items[] = {
      {vk::K_INSERT, "Numpad0", "Insert"},
      {vk::K_END, "Numpad1", "End"},
      {vk::K_DOWN, "Numpad2", "ArrowDown"},
      {vk::K_NEXT, "Numpad3", "PageDown"},
      {vk::K_LEFT, "Numpad4", "ArrowLeft"},
      {vk::K_CLEAR, "Numpad5", "Clear"},
      {vk::K_RIGHT, "Numpad6", "ArrowRight"},
      {vk::K_HOME, "Numpad7", "Home"},
      {vk::K_UP, "Numpad8", "ArrowUp"},
      {vk::K_PRIOR, "Numpad9", "PageUp"},
      {vk::K_DELETE, "NumpadDecimal", "Delete"},
  };
  for (const cluster_item& item : items) {
    expect_code_vk(0, false, false, item.vk, item.keypad,
                   "NumLock-off keypad VK maps back to Numpad");
    expect_code_vk(0, true, false, item.vk, item.navigation,
                   "navigation cluster with the extended bit keeps its code");
  }
  expect_code_vk(0, false, false, vk::K_RETURN, "Enter", "main Enter VK");
  expect_code_vk(0, true, false, vk::K_RETURN, "NumpadEnter",
                 "keypad Enter VK");
  // The NumLock state itself does not change any mapping.
  expect_code_vk(0, false, true, vk::K_HOME, "Numpad7", "NumLock on same VK");
  expect_code_vk(0, false, true, vk::K_CLEAR, "Numpad5", "NumLock on clear");
}

void test_blur_release_clears_modifiers_in_reverse_order() {
  key_state state;
  state.key(scan::K_LCONTROL, false, true, false, true);
  state.key(0x12 /* E */, false, true, false, true);
  expect(state.held_count() == 2, "modifier and letter are held");
  expect_events(state.release_all(),
                {{"KeyE", false}, {"ControlLeft", false}},
                "blur releases the newest key first, then the modifier");
  expect(state.held_count() == 0, "blur leaves nothing held");
}

}  // namespace

int main() {
  test_repeat_keydown_is_dropped();
  test_unmapped_key_is_dropped();
  test_unrecorded_key_up_is_still_sent();
  test_release_all_releases_every_held_key();
  test_numpad_is_physical_regardless_of_numlock();
  test_named_keys_match_the_web_table();
  test_layout_independence();
  test_combo_entries_match_the_web_order();
  test_combo_injection_order();
  test_scan_table_matches_the_web_codes();
  test_numlock_off_vk_cluster_is_compensated();
  test_blur_release_clears_modifiers_in_reverse_order();
  std::printf("%d checks, %d failures\n", checks, failures);
  return failures == 0 ? 0 : 1;
}
