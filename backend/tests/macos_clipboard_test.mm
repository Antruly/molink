// Runtime smoke for the macOS clipboard backend: text, a PNG image and the
// `public.html` rich-text flavour go through NSPasteboard and come back through
// the same clipboard_service the host builds. The macOS core build already
// proves the backend compiles; this is what proves it actually talks to the
// pasteboard, and that a foreign application reads the html slot the host wrote.
//
// The test takes over the general pasteboard, so it only runs when
// MOLINK_CLIPBOARD_MACOS_TEST=1 (the macOS CI job sets it) and exits 77
// otherwise, exactly like the Windows and X11 clipboard tests. It restores the
// text that was there before it started.
//
// Screen capture and input injection are not covered here: both need a TCC
// grant (screen recording, accessibility) that a hosted runner cannot give,
// and a pass without those grants would say nothing about a real desktop.
#import <AppKit/AppKit.h>

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <vector>

#include "clipboard/cf_html.h"
#include "clipboard/clipboard.h"

namespace {

using namespace molink;

int checks = 0;
int failures = 0;

void expect(bool value, const char* description) {
  ++checks;
  if (value) return;
  ++failures;
  std::fprintf(stderr, "FAIL: %s\n", description);
}

/// A 1x1 RGBA PNG, 70 bytes. Small enough to keep literal, and the bytes have
/// to survive the pasteboard unchanged: the backend stores and reads
/// NSPasteboardTypePNG directly, so a re-encode would mean the wrong type was
/// written or the TIFF fallback silently ran.
const unsigned char kOnePixelPng[] = {
    0x89, 0x50, 0x4e, 0x47, 0x0d, 0x0a, 0x1a, 0x0a, 0x00, 0x00, 0x00, 0x0d,
    0x49, 0x48, 0x44, 0x52, 0x00, 0x00, 0x00, 0x01, 0x00, 0x00, 0x00, 0x01,
    0x08, 0x06, 0x00, 0x00, 0x00, 0x1f, 0x15, 0xc4, 0x89, 0x00, 0x00, 0x00,
    0x0d, 0x49, 0x44, 0x41, 0x54, 0x78, 0xda, 0x63, 0xfc, 0xcf, 0xc0, 0x50,
    0x0f, 0x00, 0x04, 0x85, 0x01, 0x80, 0x84, 0xa9, 0x8c, 0x21, 0x00, 0x00,
    0x00, 0x00, 0x49, 0x45, 0x4e, 0x44, 0xae, 0x42, 0x60, 0x82,
};

/// Width and height from the IHDR chunk, or false when the bytes are not a
/// PNG at all.
bool png_size(const std::vector<uint8_t>& bytes, uint32_t& width,
              uint32_t& height) {
  if (bytes.size() < 24) return false;
  static const unsigned char kSignature[] = {0x89, 0x50, 0x4e, 0x47,
                                             0x0d, 0x0a, 0x1a, 0x0a};
  for (std::size_t i = 0; i < sizeof(kSignature); ++i) {
    if (bytes[i] != kSignature[i]) return false;
  }
  if (bytes[12] != 'I' || bytes[13] != 'H' || bytes[14] != 'D' ||
      bytes[15] != 'R') {
    return false;
  }
  const auto read_u32 = [&bytes](std::size_t at) {
    return (static_cast<uint32_t>(bytes[at]) << 24) |
           (static_cast<uint32_t>(bytes[at + 1]) << 16) |
           (static_cast<uint32_t>(bytes[at + 2]) << 8) |
           static_cast<uint32_t>(bytes[at + 3]);
  };
  width = read_u32(16);
  height = read_u32(20);
  return true;
}

std::string read_text(clipboard_service& clipboard) {
  std::string text;
  clipboard.request_text([&text](std::string value) { text = std::move(value); });
  return text;
}

clipboard_rich_text read_rich(clipboard_service& clipboard) {
  clipboard_rich_text value;
  clipboard.request_rich_text(
      [&value](clipboard_rich_text got) { value = std::move(got); });
  return value;
}

/// The `public.html` bytes as another application reads them: straight from
/// AppKit, without the backend in between.
std::string raw_html_slot() {
  NSData* data =
      [[NSPasteboard generalPasteboard] dataForType:NSPasteboardTypeHTML];
  if (data == nil) return std::string();
  return std::string(static_cast<const char*>([data bytes]),
                     static_cast<std::size_t>([data length]));
}

/// Publish text and raw html bytes directly, the way a foreign application
/// does: no backend code runs on the write side here.
bool write_raw_rich(const std::string& text, const std::string& html) {
  NSPasteboard* pasteboard = [NSPasteboard generalPasteboard];
  [pasteboard clearContents];
  NSString* value = [NSString stringWithUTF8String:text.c_str()];
  BOOL written = value != nil &&
                 [pasteboard setString:value forType:NSPasteboardTypeString];
  NSData* data = [NSData dataWithBytes:html.data() length:html.size()];
  written = [pasteboard setData:data forType:NSPasteboardTypeHTML] && written;
  return written == YES;
}

}  // namespace

int main() {
  if (std::getenv("MOLINK_CLIPBOARD_MACOS_TEST") == nullptr) {
    std::printf(
        "skip: set MOLINK_CLIPBOARD_MACOS_TEST=1 to replace the pasteboard\n");
    return 77;
  }

  std::string error;
  std::unique_ptr<clipboard_service> clipboard = make_macos_clipboard(error);
  expect(clipboard != nullptr, "make_macos_clipboard returns a service");
  if (!clipboard) {
    std::fprintf(stderr, "error: %s\n", error.c_str());
    return 1;
  }
  expect(clipboard->available(), "backend reports available");
  expect(clipboard->backend() == "nspasteboard", "backend is nspasteboard");
  expect(clipboard->supports_rich_text(),
         "the backend announces rich text support");

  const std::string before = read_text(*clipboard);

  // Non-ASCII and a newline: the host moves UTF-8 through this path, and a
  // backend that round-trips through a locale encoding would truncate it.
  const std::string text = "moLink 剪贴板 smoke\n第二行 line two";
  clipboard->set_text(text);
  const std::string after = read_text(*clipboard);
  expect(after == text, "text set then read back unchanged");
  std::printf("clipboard.text bytes=%zu roundtrip=%d\n", after.size(),
              after == text ? 1 : 0);

  const std::vector<uint8_t> png(
      kOnePixelPng, kOnePixelPng + sizeof(kOnePixelPng));
  expect(clipboard->set_image(png, ""), "set_image accepts a PNG");
  clipboard_image image;
  clipboard->request_image(
      [&image](clipboard_image value) { image = std::move(value); });
  expect(!image.empty(), "image read back is not empty");
  expect(image.png == png, "PNG bytes survive the pasteboard unchanged");
  uint32_t width = 0;
  uint32_t height = 0;
  const bool sized = png_size(image.png, width, height);
  expect(sized && width == 1 && height == 1, "image reads back as 1x1");
  std::printf("clipboard.image bytes=%zu %ux%u hash=%s\n", image.png.size(),
              width, height,
              clipboard_image_hash(image.png).c_str());

  // The text clipboard must still work after an image copy (an editor pasting
  // text into the same pasteboard).
  clipboard->set_text(text);
  expect(read_text(*clipboard) == text, "text still round-trips after an image");

  // --- Rich text ---------------------------------------------------------
  // A fragment with inline formatting and UTF-8, the shape Safari and Pages
  // publish. The backend's own read has to return it, and the raw AppKit slot
  // has to hold the same bytes, because that is the slot a foreign application
  // pastes from.
  const std::string rich_html =
      "<meta charset='utf-8'><p><b>molink</b> <i>rich</i> "
      "\xE5\x89\xAA\xE8\xB4\xB4\xE6\x9D\xBF</p>";
  clipboard->set_rich_text(text, rich_html);
  const clipboard_rich_text rich = read_rich(*clipboard);
  expect(rich.text == text, "rich copy keeps the plain text");
  expect(rich.html == rich_html, "rich copy reads the html fragment back");
  const std::string raw = raw_html_slot();
  expect(raw == rich_html, "a foreign reader finds the same html bytes");
  std::printf("clipboard.html bytes=%zu raw=%zu\n", rich.html.size(),
              raw.size());

  // A plain copy must not leave the previous fragment behind: pasting after a
  // plain copy has to give plain text, not yesterday's formatting.
  clipboard->set_text("plain again");
  const clipboard_rich_text plain = read_rich(*clipboard);
  expect(plain.text == "plain again", "the plain copy reads back");
  expect(plain.html.empty(), "the plain copy reports no html");
  expect(raw_html_slot().empty(), "a plain copy removes the html slot");

  // Over the cap the html is dropped and the text still goes through, so a huge
  // formatted copy degrades to a normal text copy instead of failing.
  const std::string oversized(kMaxClipboardHtmlBytes + 1, 'x');
  clipboard->set_rich_text("big text", oversized);
  const clipboard_rich_text big = read_rich(*clipboard);
  expect(big.text == "big text", "an over-cap html keeps the text");
  expect(big.html.empty(), "an over-cap html is not published");
  expect(raw_html_slot().empty(), "an over-cap html leaves no html slot");

  // Cross-platform writers frame their html as CF_HTML in the same slot. The
  // host reads it through the portable codec, so the viewer receives the
  // fragment and never the `Version:` header. A BOM and trailing NULs (both
  // seen from other macOS applications) must not survive either.
  const std::string framed = std::string("\xEF\xBB\xBF", 3) +
                             build_cf_html(rich_html) + std::string("\0\0", 2);
  expect(write_raw_rich(text, framed), "the test can publish a framed slot");
  const clipboard_rich_text decoded = read_rich(*clipboard);
  expect(decoded.text == text, "a framed copy keeps the plain text");
  expect(decoded.html == rich_html,
         "a CF_HTML-framed slot decodes to its fragment");

  clipboard->set_text(before);

  std::printf("checks=%d failures=%d\n", checks, failures);
  return failures == 0 ? 0 : 1;
}
