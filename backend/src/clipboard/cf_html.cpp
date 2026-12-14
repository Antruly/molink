#include "clipboard/cf_html.h"

#include <cstdio>
#include <optional>

namespace molink {
namespace {

/// CF_HTML offsets are written as ten-digit decimal fields. Word, Chrome and
/// LibreOffice all pad to ten, and readers that slice the value with a
/// fixed-width pattern (rather than scanning to the line break) depend on it.
constexpr std::size_t kOffsetWidth = 10;
constexpr std::size_t kMaxOffset = 9999999999ull;
/// A `SourceURL` longer than this is truncated; the field only exists so a
/// paste can resolve relative links.
constexpr std::size_t kMaxSourceUrlBytes = 2048;

constexpr std::string_view kBodyPrefix = "<html><body>\r\n<!--StartFragment-->";
constexpr std::string_view kBodySuffix = "<!--EndFragment-->\r\n</body></html>";
constexpr std::string_view kStartMarker = "<!--StartFragment-->";
constexpr std::string_view kEndMarker = "<!--EndFragment-->";

std::string offset_field(std::size_t value) {
  char buffer[kOffsetWidth + 1];
  std::snprintf(buffer, sizeof(buffer), "%0*zu", static_cast<int>(kOffsetWidth),
                value);
  return std::string(buffer);
}

/// Header lines end at CRLF, so a URL carrying one would shift every offset
/// after it. Control characters cannot appear in a header line at all.
std::string clean_source_url(std::string_view url) {
  std::size_t length = 0;
  while (length < url.size() && length < kMaxSourceUrlBytes) {
    const unsigned char ch = static_cast<unsigned char>(url[length]);
    if (ch < 0x20 || ch == 0x7f) break;
    ++length;
  }
  return std::string(url.substr(0, length));
}

std::string make_header(std::size_t start_html, std::size_t end_html,
                        std::size_t start_fragment, std::size_t end_fragment,
                        const std::string& source_url) {
  std::string header;
  header.reserve(220);
  header += "Version:1.0\r\n";
  header += "StartHTML:" + offset_field(start_html) + "\r\n";
  header += "EndHTML:" + offset_field(end_html) + "\r\n";
  header += "StartFragment:" + offset_field(start_fragment) + "\r\n";
  header += "EndFragment:" + offset_field(end_fragment) + "\r\n";
  if (!source_url.empty()) header += "SourceURL:" + source_url + "\r\n";
  return header;
}

void trim_spaces(std::string_view& value) {
  while (!value.empty() && (value.front() == ' ' || value.front() == '\t')) {
    value.remove_prefix(1);
  }
  while (!value.empty() && (value.back() == ' ' || value.back() == '\t')) {
    value.remove_suffix(1);
  }
}

/// Every field is a byte offset into the block. Padding varies between
/// publishers (some write `105`, some `0000000105`), so leading spaces and
/// leading zeros are both accepted.
bool parse_offset(std::string_view value, std::optional<std::size_t>& out) {
  trim_spaces(value);
  if (value.empty() || value.size() > 12) return false;
  std::size_t result = 0;
  for (const char ch : value) {
    if (ch < '0' || ch > '9') return false;
    result = result * 10 + static_cast<std::size_t>(ch - '0');
  }
  out = result;
  return true;
}

struct header_fields {
  bool had_version = false;
  std::optional<std::size_t> start_html;
  std::optional<std::size_t> end_html;
  std::optional<std::size_t> start_fragment;
  std::optional<std::size_t> end_fragment;
  std::string source_url;

  bool any() const {
    return had_version || start_html || end_html || start_fragment ||
           end_fragment;
  }
};

/// Consumes leading `Key:value` lines and answers where the document starts.
///
/// The scan stops at the first line that is not a known key, so a document
/// whose own first line happens to contain a colon is not mistaken for more
/// header.
std::size_t parse_header(std::string_view block, header_fields& fields) {
  std::size_t pos = 0;
  std::size_t body_begin = 0;
  while (pos < block.size()) {
    const std::size_t eol = block.find('\n', pos);
    const std::size_t line_end = eol == std::string_view::npos ? block.size() : eol;
    std::string_view line = block.substr(pos, line_end - pos);
    if (!line.empty() && line.back() == '\r') line.remove_suffix(1);
    const std::size_t colon = line.find(':');
    bool recognised = false;
    if (colon != std::string_view::npos && colon > 0) {
      const std::string_view key = line.substr(0, colon);
      std::string_view value = line.substr(colon + 1);
      if (key == "Version") {
        fields.had_version = true;
        recognised = true;
      } else if (key == "StartHTML") {
        recognised = parse_offset(value, fields.start_html);
      } else if (key == "EndHTML") {
        recognised = parse_offset(value, fields.end_html);
      } else if (key == "StartFragment") {
        recognised = parse_offset(value, fields.start_fragment);
      } else if (key == "EndFragment") {
        recognised = parse_offset(value, fields.end_fragment);
      } else if (key == "SourceURL") {
        fields.source_url = std::string(value);
        recognised = true;
      } else if (key == "StartSelection" || key == "EndSelection") {
        // A selection sub-range of the fragment. Nothing needs it: the paste
        // target takes the whole fragment.
        recognised = true;
      }
    }
    if (!recognised) break;
    if (eol == std::string_view::npos) {
      body_begin = block.size();
      break;
    }
    pos = eol + 1;
    body_begin = pos;
  }
  return body_begin;
}

std::string strip_markers(std::string_view html) {
  const std::size_t begin = html.find(kStartMarker);
  if (begin != std::string_view::npos) {
    html.remove_prefix(begin + kStartMarker.size());
  }
  const std::size_t end = html.find(kEndMarker);
  if (end != std::string_view::npos) html = html.substr(0, end);
  return std::string(html);
}

}  // namespace

std::string build_cf_html(std::string_view fragment, std::string_view source_url) {
  if (fragment.empty()) return {};
  const std::string url = clean_source_url(source_url);
  // The header width does not depend on the values (fixed-width fields), so the
  // zeroed header gives the exact size the offsets must be computed against.
  const std::size_t start_html = make_header(0, 0, 0, 0, url).size();
  const std::size_t start_fragment = start_html + kBodyPrefix.size();
  const std::size_t end_fragment = start_fragment + fragment.size();
  const std::size_t end_html = end_fragment + kBodySuffix.size();
  if (end_html > kMaxOffset) return {};
  std::string block =
      make_header(start_html, end_html, start_fragment, end_fragment, url);
  block.reserve(end_html);
  block.append(kBodyPrefix);
  block.append(fragment);
  block.append(kBodySuffix);
  return block;
}

cf_html_block parse_cf_html(std::string_view block) {
  // A clipboard slot is handed over as a NUL-terminated buffer; the terminator
  // is not part of the document and must not be pasted after the last tag.
  while (!block.empty() && block.back() == '\0') block.remove_suffix(1);
  if (block.size() >= 3 && block.substr(0, 3) == "\xEF\xBB\xBF") {
    block.remove_prefix(3);
  }

  cf_html_block out;
  if (block.empty()) return out;

  header_fields fields;
  const std::size_t body_begin = parse_header(block, fields);
  out.had_header = fields.any();
  if (!out.had_header) {
    // Some publishers put the fragment straight into the slot. The slot is
    // documented as html, so the whole block is the fragment.
    out.fragment = std::string(block);
    return out;
  }
  out.source_url = fields.source_url;

  const auto in_range = [&block](const std::optional<std::size_t>& value) {
    return value.has_value() && *value <= block.size();
  };

  // Offsets that point before StartHTML mean the publisher counted from the
  // document rather than from the block: that slice would be header text, so
  // the whole document is used instead.
  const bool fragment_points_into_body =
      !in_range(fields.start_html) || !fields.start_fragment ||
      *fields.start_fragment >= *fields.start_html;
  if (in_range(fields.start_fragment) && in_range(fields.end_fragment) &&
      *fields.start_fragment <= *fields.end_fragment &&
      fragment_points_into_body) {
    out.fragment =
        std::string(block.substr(*fields.start_fragment,
                                 *fields.end_fragment - *fields.start_fragment));
    out.used_fragment_offsets = true;
  } else if (in_range(fields.start_html) && in_range(fields.end_html) &&
             *fields.start_html < *fields.end_html) {
    out.fragment = strip_markers(
        block.substr(*fields.start_html, *fields.end_html - *fields.start_html));
  } else {
    const std::size_t first_tag = block.find('<', body_begin);
    if (first_tag != std::string_view::npos) {
      out.fragment = strip_markers(block.substr(first_tag));
    }
  }
  return out;
}

std::string decode_html_slot(std::string_view bytes, std::size_t max_bytes) {
  if (bytes.empty()) return {};
  // The frame's header rides along with the fragment, so the read ceiling is
  // the fragment cap plus header room; the fragment is measured again below.
  if (bytes.size() > max_bytes + kHtmlSlotHeaderRoom) return {};
  std::string fragment = parse_cf_html(bytes).fragment;
  if (fragment.size() > max_bytes) return {};
  return fragment;
}

}  // namespace molink
