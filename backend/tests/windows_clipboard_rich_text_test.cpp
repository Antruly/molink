// Windows-only integration test for the rich-text clipboard (`HTML Format`).
//
// It publishes text plus html through the host backend, then reads it back two
// ways: through the backend itself (what the session layer calls) and through
// raw Win32 (what Word or Chrome does on paste), re-parsing the block with the
// portable codec to prove the offsets point where a foreign application expects
// them to.
//
// Running it replaces the developer's clipboard, so it is skipped unless
// MOLINK_CLIPBOARD_WINDOWS_TEST=1. CTest treats return code 77 as a skip.

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include <cstdio>
#include <cstdlib>
#include <memory>
#include <string>

#include "clipboard/cf_html.h"
#include "clipboard/clipboard.h"

namespace {

constexpr int kSkipped = 77;

int checks = 0;
int failures = 0;

void expect(bool ok, const char* message) {
  ++checks;
  if (!ok) {
    ++failures;
    std::printf("FAIL: %s\n", message);
  }
}

/// Reads one offset out of a block the way a reader that scans for the key
/// would: everything between the colon and the line break.
std::size_t field(const std::string& block, const char* key, bool& found) {
  found = false;
  const std::string prefix = std::string(key) + ":";
  const std::size_t at = block.find(prefix);
  if (at == std::string::npos || at > 512) return 0;
  std::size_t value = 0;
  bool digits = false;
  for (std::size_t i = at + prefix.size();
       i < block.size() && block[i] != '\r' && block[i] != '\n'; ++i) {
    if (block[i] < '0' || block[i] > '9') return 0;
    value = value * 10 + static_cast<std::size_t>(block[i] - '0');
    digits = true;
  }
  found = digits;
  return value;
}

/// The `HTML Format` bytes the clipboard currently holds, straight from Win32.
std::string read_raw_html_block() {
  const UINT format = RegisterClipboardFormatW(L"HTML Format");
  std::string block;
  if (format == 0) return block;
  if (!OpenClipboard(nullptr)) return block;
  if (IsClipboardFormatAvailable(format)) {
    HANDLE data = GetClipboardData(format);
    if (data != nullptr) {
      const SIZE_T size = GlobalSize(data);
      const void* bytes = GlobalLock(data);
      if (bytes != nullptr) {
        block.assign(static_cast<const char*>(bytes),
                     static_cast<std::size_t>(size));
        GlobalUnlock(data);
      }
    }
  }
  CloseClipboard();
  while (!block.empty() && block.back() == '\0') block.pop_back();
  return block;
}

}  // namespace

int main() {
  if (std::getenv("MOLINK_CLIPBOARD_WINDOWS_TEST") == nullptr) {
    std::printf("skipped: set MOLINK_CLIPBOARD_WINDOWS_TEST=1 to run\n");
    return kSkipped;
  }

  std::string error;
  auto clipboard = molink::make_windows_clipboard(error);
  expect(clipboard != nullptr, "windows clipboard backend exists");
  if (!clipboard) return 1;
  expect(clipboard->supports_rich_text(),
         "the backend announces rich text support");

  const std::string text = "molink rich clipboard";
  const std::string html =
      "<meta charset='utf-8'><p><b>molink</b> <i>rich</i> "
      "\xE5\x89\xAA\xE8\xB4\xB4\xE6\x9D\xBF</p>";

  clipboard->set_rich_text(text, html);

  // 1. The backend's own read path: whatever the session layer would send.
  molink::clipboard_rich_text back;
  clipboard->request_rich_text(
      [&back](molink::clipboard_rich_text value) { back = std::move(value); });
  expect(back.text == text, "the plain text round-trips");
  expect(back.html == html, "the html fragment round-trips");

  // 2. The raw slot: a foreign application reads this, not the backend.
  const std::string block = read_raw_html_block();
  expect(!block.empty(), "the clipboard carries an HTML Format slot");
  bool ok = false;
  const std::size_t start_html = field(block, "StartHTML", ok);
  expect(ok, "StartHTML is present in the published block");
  const std::size_t end_html = field(block, "EndHTML", ok);
  expect(ok, "EndHTML is present in the published block");
  const std::size_t start_fragment = field(block, "StartFragment", ok);
  expect(ok, "StartFragment is present in the published block");
  const std::size_t end_fragment = field(block, "EndFragment", ok);
  expect(ok, "EndFragment is present in the published block");
  expect(end_html == block.size(),
         "EndHTML is the block length, so no html is cut off on paste");
  expect(start_html + 6 <= block.size() &&
             block.compare(start_html, 6, "<html>") == 0,
         "StartHTML lands on the document's opening tag");
  expect(start_fragment < end_fragment && end_fragment <= end_html,
         "the fragment range sits inside the document");
  expect(block.substr(start_fragment, end_fragment - start_fragment) == html,
         "the fragment range slices out exactly the html that was written");

  // 3. The portable codec agrees with the hand-computed slice, so the framing
  // the host writes is readable by the same rules the host reads others with.
  const molink::cf_html_block parsed = molink::parse_cf_html(block);
  expect(parsed.used_fragment_offsets, "the published offsets are usable");
  expect(parsed.fragment == html, "the codec reads back the same fragment");

  // 4. A plain copy must not leave the previous fragment behind: pasting after
  // a plain copy has to give plain text, not yesterday's formatting.
  clipboard->set_text("plain again");
  const std::string after_plain = read_raw_html_block();
  expect(after_plain.empty(),
         "a plain text copy removes the HTML Format slot");
  molink::clipboard_rich_text plain;
  clipboard->request_rich_text(
      [&plain](molink::clipboard_rich_text value) { plain = std::move(value); });
  expect(plain.text == "plain again", "the plain copy reads back");
  expect(plain.html.empty(), "the plain copy reports no html");

  // 5. Over the cap the html is dropped and the text still goes through, so a
  // huge formatted copy degrades to a normal text copy instead of failing.
  const std::string oversized(molink::kMaxClipboardHtmlBytes + 1, 'x');
  clipboard->set_rich_text("big text", oversized);
  molink::clipboard_rich_text big;
  clipboard->request_rich_text(
      [&big](molink::clipboard_rich_text value) { big = std::move(value); });
  expect(big.text == "big text", "an over-cap html keeps the text");
  expect(big.html.empty(), "an over-cap html is not published");

  std::printf("%d checks, %d failures\n", checks, failures);
  return failures == 0 ? 0 : 1;
}
