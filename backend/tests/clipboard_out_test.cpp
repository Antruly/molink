// Clipboard outbound rules without Win32: the poll gate, the eager fallback
// decision and the clipboard-files card model shared with the native shell.
#include <cstdio>
#include <string>
#include <vector>

#include "clipboard_out.h"

namespace {

using namespace molink::clipboard_files;
using namespace molink::clipboard_out;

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

void expect_u64(std::uint64_t actual, std::uint64_t expected,
                const char* description) {
  ++checks;
  if (actual == expected) return;
  ++failures;
  std::fprintf(stderr, "FAIL: %s\n  expected: %llu\n  actual:   %llu\n",
               description, static_cast<unsigned long long>(expected),
               static_cast<unsigned long long>(actual));
}

entry file(std::uint32_t id, const std::string& name, std::uint64_t size) {
  entry item;
  item.id = id;
  item.name = name;
  item.size = size;
  return item;
}

void test_poll_gate_interval_and_sequence_dedupe() {
  poll_gate gate(1000);
  expect(!gate.due(0, false, true, 7), "disabled never polls");
  expect(!gate.due(0, true, false, 7), "disconnected never polls");
  expect(!gate.due(0, true, true, 0), "sequence 0 is unavailable");

  expect(gate.due(100, true, true, 5), "the first sequence polls at once");
  expect(!gate.due(500, true, true, 5),
         "an unchanged sequence is deduped even after the interval");
  expect(!gate.due(1100, true, true, 5), "same sequence stays deduped");
  expect(!gate.due(1500, true, true, 6),
         "a new sequence waits for the poll interval");
  expect(gate.due(2100, true, true, 6), "the new sequence polls after 1 s");
  expect(!gate.due(2500, true, true, 7), "the next change waits again");
  expect(gate.due(3100, true, true, 7), "and is delivered on the next interval");
}

void test_poll_gate_event_path_and_stop_on_disconnect() {
  poll_gate gate(1000);
  expect(gate.due(1000, true, true, 3), "first change due");
  // WM_CLIPBOARDUPDATE already handled sequence 4; the poll must not resend.
  gate.mark_read(4, 1200);
  expect(!gate.due(2500, true, true, 4), "event-handled sequence is deduped");
  expect(gate.due(3600, true, true, 5), "a later change still polls");
  expect(!gate.due(4000, true, false, 6),
         "disconnect stops polling and forgets the gate");
  expect(gate.due(4500, true, true, 6),
         "reconnecting reads the current clipboard once");
}

void test_poll_gate_interval_is_configurable_and_clock_safe() {
  poll_gate fast(500);
  expect(fast.due(1000, true, true, 1), "first poll");
  expect(!fast.due(1499, true, true, 2), "still inside the configured 500 ms");
  expect(fast.due(1500, true, true, 2), "500 ms is enough");
  expect(!fast.due(900, true, true, 3),
         "a clock that moved backwards does not poll early");
  expect(fast.due(2000, true, true, 3), "polling resumes when time catches up");
}

void test_stream_mode_caps_like_delayed_offer() {
  std::vector<entry> raw;
  for (std::uint32_t i = 1; i <= 10; ++i) {
    raw.push_back(file(i, "f" + std::to_string(i) + ".txt", 10));
  }
  const outbound_plan plan = plan_outbound(true, raw);
  expect(plan.mode == outbound_mode::stream,
         "a streaming host keeps the delayed offer mode");
  expect(plan.files.size() == max_files, "delayed offer keeps eight files");
  expect(plan.omitted == 2, "the rest are omitted");
  expect_u64(plan.bytes, 80, "the kept bytes are summed");
}

void test_eager_fallback_accepts_small_selection() {
  std::vector<entry> raw;
  raw.push_back(file(1, "a.txt", 10));
  raw.push_back(file(2, "b.txt", 25));
  const outbound_plan plan = plan_outbound(false, raw);
  expect(plan.mode == outbound_mode::eager,
         "a host without stream gets the eager fallback");
  expect(plan.files.size() == 2, "both files are uploaded eagerly");
  expect(plan.omitted == 0, "nothing is omitted");
  expect_u64(plan.bytes, 35, "the eager plan reports total bytes");
  expect(plan.files[0].name == "a.txt" && plan.files[1].name == "b.txt",
         "the selection order is preserved");
}

void test_eager_fallback_rejects_over_cap_or_invalid() {
  std::vector<entry> big;
  big.push_back(file(1, "small.txt", 10));
  big.push_back(file(2, "huge.bin", eager_max_file_bytes + 1));
  const outbound_plan over_file = plan_outbound(false, big);
  expect(over_file.mode == outbound_mode::none,
         "a file over 256 MiB leaves the whole eager selection unsent");
  expect(over_file.files.empty(), "no partial eager upload is planned");
  expect(over_file.omitted == 2, "all entries are reported omitted");

  std::vector<entry> total;
  total.push_back(file(1, "a.bin", eager_max_total_bytes / 2 + 1));
  total.push_back(file(2, "b.bin", eager_max_total_bytes / 2));
  const outbound_plan over_total = plan_outbound(false, total);
  expect(over_total.mode == outbound_mode::none,
         "the eager total cap is 256 MiB");
  expect(over_total.files.empty(), "the total cap is all-or-nothing");

  std::vector<entry> exactly;
  exactly.push_back(file(1, "a.bin", eager_max_total_bytes));
  const outbound_plan at_cap = plan_outbound(false, exactly);
  expect(at_cap.mode == outbound_mode::eager,
         "exactly 256 MiB fits the inclusive eager cap");

  std::vector<entry> invalid;
  invalid.push_back(file(1, "ok.txt", 1));
  invalid.push_back(file(2, "../escape.txt", 1));
  const outbound_plan rejected = plan_outbound(false, invalid);
  expect(rejected.mode == outbound_mode::none,
         "an unsafe name leaves the eager selection unsent");
  expect(rejected.omitted == 2, "the invalid batch is counted as omitted");
}

void test_card_filters_sorts_and_summarizes() {
  std::vector<entry> raw;
  raw.push_back(file(3, "zeta.txt", 30));
  raw.push_back(file(1, "Alpha.txt", 10));
  raw.push_back(file(2, "alpha.txt", 20));
  raw.push_back(file(0, "no-id.txt", 5));
  raw.push_back(file(4, "", 9));
  const offer_card card = build_offer_card(raw, 2, true);
  expect(card.files.size() == 3, "only entries with id and name remain");
  expect_u64(card.total_bytes, 60, "the card sums valid file bytes");
  expect(card.omitted == 4, "host omitted plus invalid entries are reported");
  expect(card.nested_rdp, "the nested-RDP badge is kept");
  expect(card.can_receive_all(), "a non-empty card can receive all");
  expect(card.files[0].name == "Alpha.txt" && card.files[0].id == 1,
         "names sort case-insensitively");
  expect(card.files[1].name == "alpha.txt" && card.files[1].id == 2,
         "equal lower-case names keep id order");
  expect_eq(card.files[2].name, "zeta.txt", "the last name sorts last");

  offer_card_file found;
  expect(card.find(2, &found) && found.name == "alpha.txt" &&
             found.size == 20,
         "find returns the row for a per-item pull");
  expect(!card.find(99, &found), "an unknown id is not found");
}

void test_empty_card() {
  const offer_card card = build_offer_card({}, 0, false);
  expect(card.files.empty(), "an empty announcement gives an empty card");
  expect(!card.can_receive_all(), "an empty card cannot receive all");
  expect_u64(card.total_bytes, 0, "an empty card has zero bytes");
}

}  // namespace

int main() {
  test_poll_gate_interval_and_sequence_dedupe();
  test_poll_gate_event_path_and_stop_on_disconnect();
  test_poll_gate_interval_is_configurable_and_clock_safe();
  test_stream_mode_caps_like_delayed_offer();
  test_eager_fallback_accepts_small_selection();
  test_eager_fallback_rejects_over_cap_or_invalid();
  test_card_filters_sorts_and_summarizes();
  test_empty_card();
  std::printf("%d checks, %d failures\n", checks, failures);
  return failures == 0 ? 0 : 1;
}
