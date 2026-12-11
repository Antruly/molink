#pragma once

#include <cstddef>
#include <cstdint>
#include <vector>

namespace molink {

/// Converts a premultiplied BGRA cursor bitmap into the non-premultiplied RGBA
/// the wire format carries.
///
/// Both places a cursor bitmap comes from hand over premultiplied BGRA: a
/// Windows DIB filled by DrawIconEx and a CGBitmapContext created with
/// kCGImageAlphaPremultipliedFirst on macOS. X11 is the odd one out (XFixes
/// reports ARGB), so it keeps its own conversion.
///
/// `stride` is the source row pitch in bytes and may be wider than `width * 4`
/// because both platforms pad rows to a DWORD boundary. The padding is never
/// read.
///
/// Returns false when the geometry is inconsistent: no pixels, a non-positive
/// size, or a stride too small for one row.
bool rgba_from_premultiplied_bgra(const uint8_t* pixels, int width, int height,
                                  std::size_t stride,
                                  std::vector<uint8_t>& rgba);

/// FNV-1a 32-bit over a cursor's pixels, size and hotspot.
///
/// The host only resends the `cursor` message when the serial changes, so the
/// value must cover everything the page paints and must be stable for repeated
/// reads of the same shape. A cursor bitmap is at most a few kilobytes, so the
/// hash costs less than the comparison it replaces.
uint32_t cursor_shape_serial(const uint8_t* rgba, std::size_t bytes,
                             uint16_t width, uint16_t height, uint16_t hotspot_x,
                             uint16_t hotspot_y);

}  // namespace molink
