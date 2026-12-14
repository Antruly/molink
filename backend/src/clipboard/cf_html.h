#pragma once

#include <cstddef>
#include <string>
#include <string_view>

namespace molink {

/// The Windows `HTML Format` clipboard slot, as decoded.
///
/// Windows is the only platform whose rich-text clipboard flavour is a framed
/// document rather than the fragment itself: the slot holds a header with byte
/// offsets into the very same block, and the html a paste should use sits
/// between two markers. Every consumer (Word, Chrome, LibreOffice) parses that
/// header, so both halves of the codec are portable string logic and are
/// covered by a test that runs on every OS.
struct cf_html_block {
  /// The html between the fragment markers. Empty when the block carries no
  /// usable fragment; callers then treat the clipboard as plain text.
  std::string fragment;
  /// `SourceURL` when the publisher wrote one, for logging only.
  std::string source_url;
  /// A `Version:` header was found. Publishers that put raw html in the slot
  /// leave this false and still get their html through.
  bool had_header = false;
  /// `StartFragment`/`EndFragment` were in range and used. False means the
  /// fragment came from the whole document (header claimed impossible
  /// offsets, or none at all).
  bool used_fragment_offsets = false;
};

/// Wrap `fragment` in a CF_HTML block with a byte-accurate header.
///
/// Offsets are emitted as fixed ten-digit fields, which is what Word and Chrome
/// write and what readers that slice the header with a fixed-width pattern
/// expect. `source_url` is optional; a value containing CR/LF is truncated at
/// the first line break because a header line break would invalidate every
/// offset after it. Returns an empty string for an empty fragment: a block
/// without html must not be published at all.
std::string build_cf_html(std::string_view fragment,
                          std::string_view source_url = {});

/// Decode a CF_HTML block leniently.
///
/// Out-of-range offsets, offsets that point back into the header, a missing
/// header and trailing NULs all degrade to something usable instead of an
/// empty result: the worst case is the whole document as the fragment, and
/// comments are ignored by every html consumer.
cf_html_block parse_cf_html(std::string_view block);

/// Header room allowed on top of `max_bytes` when reading a rich-text slot.
/// A frame carries a `Version:` line and four ten-digit offsets, so the block
/// is always a little larger than the fragment it describes.
constexpr std::size_t kHtmlSlotHeaderRoom = 16 * 1024;

/// Decode a platform's rich-text clipboard slot into the fragment to ship.
///
/// The two shapes in the wild are the fragment itself (macOS `public.html`,
/// X11 `text/html`) and a framed document (Windows `HTML Format`, and whatever
/// a cross-platform application leaves behind on the other two). A BOM and
/// trailing NULs are stripped either way, so callers get exactly the html the
/// publisher meant. Returns an empty string when the slot is empty or over
/// `max_bytes`; the caller then treats the copy as plain text.
std::string decode_html_slot(std::string_view bytes, std::size_t max_bytes);

}  // namespace molink
