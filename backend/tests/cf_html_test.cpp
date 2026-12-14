// CF_HTML codec: the framed document Windows puts in the "HTML Format"
// clipboard slot.
//
// The framing is pure string logic, so the offsets Word and Chrome rely on are
// checked here on every OS instead of only on a Windows runner.

#include <cstdio>
#include <string>

#include "clipboard/cf_html.h"

namespace {

using molink::build_cf_html;
using molink::cf_html_block;
using molink::decode_html_slot;
using molink::parse_cf_html;

int checks = 0;
int failures = 0;

void expect(bool value, const char* message) {
  ++checks;
  if (!value) {
    ++failures;
    std::printf("FAIL: %s\n", message);
  }
}

void expect_eq(const std::string& actual, const std::string& expected,
               const char* message) {
  ++checks;
  if (actual != expected) {
    ++failures;
    std::printf("FAIL: %s (got %zu bytes, wanted %zu)\n", message,
                actual.size(), expected.size());
  }
}

/// Reads one offset the way a consumer that does not trust the ordering would:
/// scan for the key, then take everything up to the line break.
std::size_t read_field(const std::string& block, const char* key,
                       bool& found) {
  found = false;
  const std::string prefix = std::string(key) + ":";
  const std::size_t at = block.find(prefix);
  if (at == std::string::npos || at > 512) return 0;
  const std::size_t value_begin = at + prefix.size();
  const std::size_t eol = block.find('\n', value_begin);
  if (eol == std::string::npos) return 0;
  std::size_t end = eol;
  if (end > value_begin && block[end - 1] == '\r') --end;
  std::size_t value = 0;
  bool digits = false;
  for (std::size_t i = value_begin; i < end; ++i) {
    if (block[i] < '0' || block[i] > '9') return 0;
    value = value * 10 + static_cast<std::size_t>(block[i] - '0');
    digits = true;
  }
  found = digits;
  return value;
}

/// Builds a block the way another application would: the header's own length
/// depends on the digits of the offsets, so they are fixed up until the length
/// stops moving. `pad` selects Word-style ten-digit fields or the unpadded
/// single-line-break form older writers emit.
std::string build_external_block(const std::string& body, bool pad,
                                 bool with_selection = false,
                                 const std::string& source_url = {}) {
  const std::string eol = pad ? "\r\n" : "\n";
  const std::string marker_begin = "<!--StartFragment-->";
  const std::string marker_end = "<!--EndFragment-->";
  const std::size_t fragment_in_body = body.find(marker_begin) + marker_begin.size();
  const std::size_t fragment_end_in_body = body.find(marker_end);
  const auto field = [pad](std::size_t value) {
    std::string digits = std::to_string(value);
    if (pad && digits.size() < 10) digits.insert(0, 10 - digits.size(), '0');
    return digits;
  };
  std::size_t start_html = 0;
  std::size_t start_fragment = 0;
  std::size_t end_fragment = 0;
  std::string block;
  for (int pass = 0; pass < 8; ++pass) {
    std::string header = "Version:1.0" + eol;
    header += "StartHTML:" + field(start_html) + eol;
    header += "EndHTML:" + field(start_html + body.size()) + eol;
    header += "StartFragment:" + field(start_fragment) + eol;
    header += "EndFragment:" + field(end_fragment) + eol;
    if (with_selection) {
      header += "StartSelection:" + field(start_fragment) + eol;
      header += "EndSelection:" + field(end_fragment) + eol;
    }
    if (!source_url.empty()) header += "SourceURL:" + source_url + eol;
    const std::size_t next_start_html = header.size();
    const std::size_t next_start_fragment = header.size() + fragment_in_body;
    const std::size_t next_end_fragment = header.size() + fragment_end_in_body;
    const bool stable = next_start_html == start_html &&
                        next_start_fragment == start_fragment &&
                        next_end_fragment == end_fragment;
    start_html = next_start_html;
    start_fragment = next_start_fragment;
    end_fragment = next_end_fragment;
    block = header + body;
    if (stable) break;
  }
  return block;
}

void test_offsets_point_at_the_document_and_the_fragment() {
  const std::string fragment = "<p><b>molink</b> <i>rich</i> text</p>";
  const std::string block = build_cf_html(fragment);
  expect(!block.empty(), "a non-empty fragment produces a block");

  bool ok = false;
  const std::size_t start_html = read_field(block, "StartHTML", ok);
  expect(ok, "StartHTML is present and numeric");
  const std::size_t end_html = read_field(block, "EndHTML", ok);
  expect(ok, "EndHTML is present and numeric");
  const std::size_t start_fragment = read_field(block, "StartFragment", ok);
  expect(ok, "StartFragment is present and numeric");
  const std::size_t end_fragment = read_field(block, "EndFragment", ok);
  expect(ok, "EndFragment is present and numeric");

  expect(start_html < end_html, "the document range moves forward");
  expect(start_html <= start_fragment, "the fragment starts after the header");
  expect(start_fragment < end_fragment, "the fragment range moves forward");
  expect(end_fragment <= end_html, "the fragment ends inside the document");
  expect(end_html == block.size(),
         "EndHTML is the block length, so nothing follows the document");
  expect_eq(block.substr(start_fragment, end_fragment - start_fragment),
            fragment, "the fragment range slices out the html exactly");
  expect(block.compare(start_html, 6, "<html>") == 0,
         "StartHTML lands on the document's opening tag");
}

void test_header_fields_are_ten_digits_wide() {
  const std::string block =
      build_cf_html("<span>x</span>", "https://example.invalid/page");
  for (const char* key :
       {"StartHTML", "EndHTML", "StartFragment", "EndFragment"}) {
    const std::string prefix = std::string(key) + ":";
    const std::size_t at = block.find(prefix);
    expect(at != std::string::npos, "the header carries every offset field");
    if (at == std::string::npos) continue;
    const std::size_t value_begin = at + prefix.size();
    bool padded = value_begin + 10 <= block.size();
    for (std::size_t i = value_begin; padded && i < value_begin + 10; ++i) {
      padded = block[i] >= '0' && block[i] <= '9';
    }
    expect(padded, "an offset is a fixed ten-digit field");
    expect(value_begin + 10 < block.size() &&
               block[value_begin + 10] == '\r',
           "the ten digits end at the line break");
  }
  expect(block.find("Version:1.0\r\n") == 0,
         "the header starts with the version line");
}

void test_round_trip_keeps_multibyte_and_newlines() {
  // A browser selection with CJK text and a line break inside a paragraph:
  // offsets are byte offsets, so a code-point count would misplace the tail.
  const std::string fragment =
      "<p>第一行<br>second line \xe2\x80\x94 dash</p>\r\n<p>x</p>";
  const std::string block = build_cf_html(fragment, "https://example.invalid/");
  const cf_html_block parsed = parse_cf_html(block);
  expect(parsed.had_header, "the built block is recognised as CF_HTML");
  expect(parsed.used_fragment_offsets, "the fragment offsets are used");
  expect_eq(parsed.fragment, fragment, "the fragment round-trips byte for byte");
  expect_eq(parsed.source_url, "https://example.invalid/",
            "SourceURL is carried through");
}

void test_empty_fragment_builds_nothing() {
  expect(build_cf_html("").empty(), "an empty fragment has no block");
}

void test_source_url_cannot_break_the_header() {
  const std::string block =
      build_cf_html("<b>x</b>", "https://example.invalid/\r\nStartHTML:1");
  const cf_html_block parsed = parse_cf_html(block);
  expect_eq(parsed.fragment, "<b>x</b>",
            "a URL with a line break is truncated instead of shifting offsets");
  expect(block.find("StartHTML:1\r\n") == std::string::npos,
            "the injected header line never reaches the block");
}

void test_missing_header_takes_the_block_as_fragment() {
  // Some publishers (and older Office versions) put the fragment itself in the
  // slot with no Version line.
  const cf_html_block parsed = parse_cf_html("<p>raw</p>");
  expect(!parsed.had_header, "a raw fragment is not mistaken for a header");
  expect_eq(parsed.fragment, "<p>raw</p>", "the raw block is the fragment");
}

void test_trailing_nul_is_not_pasted() {
  std::string block = build_cf_html("<p>nul</p>");
  block.push_back('\0');
  block.push_back('\0');
  const cf_html_block parsed = parse_cf_html(block);
  expect_eq(parsed.fragment, "<p>nul</p>", "trailing NULs are trimmed");
}

void test_unpadded_offsets_are_accepted() {
  // Word 2003-era writers emit unpadded values and LF-only line breaks; the
  // arithmetic must not care.
  const std::string body =
      "<html><body><!--StartFragment--><i>y</i><!--EndFragment-->"
      "</body></html>";
  const std::string block = build_external_block(body, false);
  expect(block.find("StartHTML:") != std::string::npos,
         "the unpadded header carries the offsets");

  const cf_html_block parsed = parse_cf_html(block);
  expect(parsed.had_header, "an unpadded header is still a header");
  expect(parsed.used_fragment_offsets, "unpadded offsets are used");
  expect_eq(parsed.fragment, "<i>y</i>", "unpadded offsets slice correctly");
}

void test_impossible_offsets_fall_back_to_the_document() {
  // Offsets past the end of the block (a truncated clipboard hand-over) must
  // not read out of bounds and must not lose the html.
  std::string block =
      "Version:1.0\r\nStartHTML:0000000040\r\nEndHTML:0009999999\r\n"
      "StartFragment:0008888888\r\nEndFragment:0009999998\r\n"
      "<html><body><!--StartFragment--><u>z</u><!--EndFragment--></body></html>";
  const cf_html_block parsed = parse_cf_html(block);
  expect(parsed.had_header, "the header is read");
  expect(!parsed.used_fragment_offsets, "the impossible offsets are rejected");
  expect_eq(parsed.fragment, "<u>z</u>",
            "the fallback still returns the fragment, markers stripped");
}

void test_offsets_relative_to_the_document_are_rejected() {
  // A publisher that counted from the document start would have the fragment
  // offsets point into the header text. That slice must never become html.
  std::string block =
      "Version:1.0\r\nStartHTML:0000000100\r\nEndHTML:0000000200\r\n"
      "StartFragment:0000000020\r\nEndFragment:0000000030\r\n"
      "<html><body><!--StartFragment--><b>q</b><!--EndFragment--></body></html>";
  const cf_html_block parsed = parse_cf_html(block);
  expect(!parsed.used_fragment_offsets,
         "offsets pointing into the header are rejected");
  expect_eq(parsed.fragment, "<b>q</b>",
            "the document is used instead of header bytes");
  expect(parsed.fragment.find("Version") == std::string::npos,
         "no header text leaks into the fragment");
}

void test_chrome_shaped_block_is_understood() {
  // Shape of what Chrome writes for a formatted selection: ten-digit fields,
  // CRLF header, the selection pair and a SourceURL line.
  const std::string body =
      "<html><body>\r\n<!--StartFragment-->"
      "<meta charset='utf-8'><span style=\"font-weight:700\">bold</span>"
      "<!--EndFragment-->\r\n</body></html>";
  const std::string block = build_external_block(
      body, true, true, "https://example.invalid/a");

  const cf_html_block parsed = parse_cf_html(block);
  expect(parsed.used_fragment_offsets, "Chrome's offsets are used");
  expect(parsed.fragment.find("<span style=") != std::string::npos,
         "the styled fragment is returned whole");
  expect(parsed.fragment.find("<!--StartFragment-->") == std::string::npos,
         "the marker comment is not part of the fragment");
  expect_eq(parsed.source_url, "https://example.invalid/a",
            "SourceURL is read past the selection fields");
}

void test_utf8_bom_is_dropped() {
  std::string block = build_cf_html("<p>bom</p>");
  block.insert(0, "\xEF\xBB\xBF");
  // Inserting before the header shifts every offset, which is exactly what a
  // lenient reader has to survive: the header's own numbers still point at the
  // document because the BOM is removed before offsets are applied.
  const cf_html_block parsed = parse_cf_html(block);
  expect(parsed.had_header, "a BOM does not hide the header");
  expect_eq(parsed.fragment, "<p>bom</p>", "a BOM does not shift the fragment");
}

/// Whatever shape a platform's rich-text slot holds becomes the fragment the
/// host ships: the fragment as-is, or a frame decoded through the same codec;
/// BOM and trailing NULs never reach the wire, and over-cap html degrades to
/// "no html" so the plain text still travels.
void test_slot_decoding_covers_both_shapes() {
  const std::string fragment = "<p>slot <b>html</b></p>";
  // A small cap keeps the block under a few KiB; the rule under test is the
  // comparison, not the production 512 KiB number.
  const std::size_t cap = 4 * 1024;

  expect_eq(decode_html_slot(fragment, cap), fragment,
            "a raw fragment passes through unchanged");
  expect_eq(decode_html_slot(std::string("\xEF\xBB\xBF", 3) + fragment, cap),
            fragment, "a BOM is stripped from a raw fragment");
  expect_eq(decode_html_slot(fragment + std::string("\0\0", 2), cap), fragment,
            "trailing NULs are stripped from a raw fragment");
  expect_eq(decode_html_slot(build_cf_html(fragment), cap), fragment,
            "a framed slot decodes to its fragment");
  expect_eq(decode_html_slot(std::string("\xEF\xBB\xBF", 3) +
                                 build_cf_html(fragment) + std::string("\0\0", 2),
                             cap),
            fragment, "a framed slot survives a BOM and trailing NULs");
  expect(decode_html_slot(std::string(), cap).empty(), "an empty slot is empty");
  expect(decode_html_slot(std::string(cap + 1, 'x'), cap).empty(),
         "an over-cap fragment is reported as no html");
  // The frame's header is not counted against the fragment cap: a fragment
  // exactly at the cap still arrives when it travels framed.
  const std::string at_cap(cap, 'y');
  expect_eq(decode_html_slot(build_cf_html(at_cap), cap), at_cap,
            "a fragment at the cap survives framing");
  expect(decode_html_slot(std::string(cap + molink::kHtmlSlotHeaderRoom + 1, 'z'),
                          cap)
             .empty(),
         "a slot far over the cap is refused before decoding");
}

}  // namespace

int main() {
  test_offsets_point_at_the_document_and_the_fragment();
  test_header_fields_are_ten_digits_wide();
  test_round_trip_keeps_multibyte_and_newlines();
  test_empty_fragment_builds_nothing();
  test_source_url_cannot_break_the_header();
  test_missing_header_takes_the_block_as_fragment();
  test_trailing_nul_is_not_pasted();
  test_unpadded_offsets_are_accepted();
  test_impossible_offsets_fall_back_to_the_document();
  test_offsets_relative_to_the_document_are_rejected();
  test_chrome_shaped_block_is_understood();
  test_utf8_bom_is_dropped();
  test_slot_decoding_covers_both_shapes();
  std::printf("%d checks, %d failure(s)\n", checks, failures);
  return failures == 0 ? 0 : 1;
}
