// Runtime smoke for the macOS clipboard backend: a text and a PNG image go
// through NSPasteboard and come back through the same clipboard_service the
// host builds. The macOS core build already proves the backend compiles; this
// is what proves it actually talks to the pasteboard.
//
// The test takes over the general pasteboard, so it only runs when
// MOLINK_CLIPBOARD_MACOS_TEST=1 (the macOS CI job sets it) and exits 77
// otherwise, exactly like the Windows and X11 clipboard tests. It restores the
// text that was there before it started.
//
// Screen capture and input injection are not covered here: both need a TCC
// grant (screen recording, accessibility) that a hosted runner cannot give,
// and a pass without those grants would say nothing about a real desktop.
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <vector>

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

  clipboard->set_text(before);

  std::printf("checks=%d failures=%d\n", checks, failures);
  return failures == 0 ? 0 : 1;
}
