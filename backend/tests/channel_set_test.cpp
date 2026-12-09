// hello channel-set negotiation, without a socket or a JSON parser.
#include <cstdio>
#include <string>
#include <vector>

#include "protocol/channel_set.h"

namespace {

using namespace molink::protocol;

int checks = 0;
int failures = 0;

void expect(bool value, const char* description) {
  ++checks;
  if (value) return;
  ++failures;
  std::fprintf(stderr, "FAIL: %s\n", description);
}

void test_host_serves_every_channel_in_the_vocabulary() {
  for (uint32_t index = 0; index < channel_count; ++index) {
    const auto channel = static_cast<session_channel>(index);
    expect(channel_enabled(kHostChannels, channel),
           "the host serves this channel");
    expect(kChannelsAll == kHostChannels,
           "the legacy default is exactly what the host serves");
  }
}

void test_terminal_only_session_keeps_its_channel() {
  // A terminal pane declares exactly one channel. The intersection must keep
  // it; dropping `terminal` from the host mask silently emptied that session
  // and refused every term-open, which the functional suite caught.
  const channel_declaration d = read_channel_names(true, {"terminal"});
  expect(d.declared, "a terminal-only list is declared");
  expect(channel_enabled(d.channels, session_channel::terminal),
         "a terminal-only session keeps the terminal channel");
  expect(d.channels == channel_bit(session_channel::terminal),
         "a terminal-only session carries nothing else");
  expect(!channels_want_video(d.channels),
         "a terminal-only session is not sent frames");
}

void test_absent_field_is_the_legacy_default() {
  const channel_declaration d = read_channel_names(false, {});
  expect(!d.declared, "no list is reported as not declared");
  expect(d.channels == kHostChannels, "no list keeps every host channel");
  expect(d.unknown == 0, "no list has no unknown names");
}

void test_known_names_intersect() {
  const channel_declaration d =
      read_channel_names(true, {"video", "input", "clipboard"});
  expect(d.declared, "a readable list is declared");
  expect(d.channels == (channel_bit(session_channel::video) |
                        channel_bit(session_channel::input) |
                        channel_bit(session_channel::clipboard)),
         "only the named channels are kept");
  expect(!channel_enabled(d.channels, session_channel::audio),
         "an unnamed channel is off");
  expect(d.unknown == 0, "known names are not counted as unknown");
  expect(channels_want_video(d.channels),
         "a declared list that includes video still gets a picture");
  {
    channel_declaration files{};
    files.declared = true;
    files.channels = channel_bit(session_channel::files) |
                     channel_bit(session_channel::terminal);
    expect(!channels_want_video(files.channels),
           "a list without video must not be sent frames");
  }
  expect(channels_want_video(kChannelsAll),
         "the legacy default keeps video on");

}

void test_duplicates_do_not_change_the_set() {
  const channel_declaration once = read_channel_names(true, {"audio"});
  const channel_declaration twice =
      read_channel_names(true, {"audio", "audio", "audio"});
  expect(once.channels == twice.channels,
         "repeating a name does not change the set");
}

void test_unknown_names_are_ignored_next_to_known_ones() {
  const channel_declaration d =
      read_channel_names(true, {"video", "hologram", "video+"});
  expect(d.declared, "the list is still usable");
  expect(d.channels == channel_bit(session_channel::video),
         "only the known name survives");
  expect(d.unknown == 2, "both unknown names are counted");
}

void test_a_list_with_no_known_name_is_legacy() {
  // A typo must not silently turn every channel off; the session keeps the
  // behaviour it had before the field existed, and the log shows the names.
  const channel_declaration d =
      read_channel_names(true, {"Video", "screen", "term"});
  expect(!d.declared, "an all-unknown list is not a declaration");
  expect(d.channels == kHostChannels, "an all-unknown list keeps every channel");
  expect(d.unknown == 3, "the unknown names are still counted");
}

void test_empty_list_is_an_explicit_opt_out() {
  const channel_declaration d = read_channel_names(true, {});
  expect(d.declared, "an empty array is a declaration");
  expect(d.channels == 0, "an empty array asks for no channels");
  expect(channel_list_string(d.channels) == "none",
         "an empty set logs as none");
}

void test_terminal_is_recognized_and_granted() {
  session_channel channel = session_channel::video;
  expect(channel_from_name("terminal", channel),
         "terminal is part of the vocabulary");
  expect(channel == session_channel::terminal, "the name maps to terminal");
  const channel_declaration d = read_channel_names(true, {"terminal"});
  expect(d.declared, "asking for terminal is a declaration");
  expect(d.channels == channel_bit(session_channel::terminal),
         "the host grants terminal unless the setting is off");
}

void test_names_are_exact() {
  session_channel channel = session_channel::video;
  expect(!channel_from_name("Video", channel),
         "a differently cased name is unknown");
  expect(!channel_from_name("clip", channel), "a prefix is unknown");
  expect(channel_from_name("clipboard", channel), "the exact name matches");
}

void test_refusals_name_only_what_was_asked_and_held_back() {
  const uint32_t asked = channel_bit(session_channel::video) |
                         channel_bit(session_channel::terminal);
  const uint32_t granted = channel_bit(session_channel::video);
  const std::vector<std::string> refused =
      channel_refused_names(asked, granted);
  expect(refused.size() == 1, "one asked channel was held back");
  expect(!refused.empty() && refused[0] == "terminal",
         "the refusal is named terminal");
  expect(channel_refused_names(granted, granted).empty(),
         "a fully granted request has no refusal");
  expect(channel_refused_names(0, granted).empty(),
         "a viewer that asked for nothing has no refusal");
  // Granted channels the viewer never asked for are not refusals: a legacy
  // hello gets the whole host vocabulary and must not be told it was denied.
  expect(channel_refused_names(channel_bit(session_channel::video),
                               kHostChannels)
             .empty(),
         "extra grants are not reported as refusals");
}

void test_list_string_is_stable_and_ordered() {
  const uint32_t mask = channel_bit(session_channel::chat) |
                        channel_bit(session_channel::video) |
                        channel_bit(session_channel::audio);
  expect(channel_list_string(mask) == "video,audio,chat",
         "the log list follows the enum order");
  expect(channel_list_string(0) == "none", "an empty mask logs as none");
  expect(channel_list_string(kHostChannels) ==
             "video,audio,input,clipboard,files,chat,terminal",
         "the full set names every served channel");
}

}  // namespace

int main() {
  test_host_serves_every_channel_in_the_vocabulary();
  test_terminal_only_session_keeps_its_channel();
  test_absent_field_is_the_legacy_default();
  test_known_names_intersect();
  test_duplicates_do_not_change_the_set();
  test_unknown_names_are_ignored_next_to_known_ones();
  test_a_list_with_no_known_name_is_legacy();
  test_empty_list_is_an_explicit_opt_out();
  test_terminal_is_recognized_and_granted();
  test_names_are_exact();
  test_refusals_name_only_what_was_asked_and_held_back();
  test_list_string_is_stable_and_ordered();
  if (failures != 0) {
    std::fprintf(stderr, "%d/%d checks failed\n", failures, checks);
    return 1;
  }
  std::printf("channel_set: %d checks passed\n", checks);
  return 0;
}
