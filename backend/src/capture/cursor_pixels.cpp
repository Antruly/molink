#include "capture/cursor_pixels.h"

namespace molink {
namespace {

/// Undoes premultiplication. Division rounds to nearest instead of truncating
/// so a half-transparent edge pixel does not drift darker each time the shape
/// is re-encoded; `alpha == 255` is copied verbatim, which keeps opaque shapes
/// bit-exact.
uint8_t unpremultiply(uint8_t value, uint8_t alpha) {
  if (alpha == 0) return 0;
  if (alpha == 255 || value == 0) return value;
  const unsigned scaled =
      (static_cast<unsigned>(value) * 255u + static_cast<unsigned>(alpha) / 2u) /
      static_cast<unsigned>(alpha);
  return static_cast<uint8_t>(scaled > 255u ? 255u : scaled);
}

void hash_bytes(uint32_t& hash, const void* data, std::size_t bytes) {
  const auto* bytes_in = static_cast<const uint8_t*>(data);
  for (std::size_t i = 0; i < bytes; ++i) {
    hash ^= bytes_in[i];
    hash *= 16777619u;  // FNV-1a 32-bit prime
  }
}

void hash_u16(uint32_t& hash, uint16_t value) {
  hash_bytes(hash, &value, sizeof(value));
}

}  // namespace

bool rgba_from_premultiplied_bgra(const uint8_t* pixels, int width, int height,
                                  std::size_t stride,
                                  std::vector<uint8_t>& rgba) {
  if (pixels == nullptr || width <= 0 || height <= 0) return false;
  const std::size_t row_bytes = static_cast<std::size_t>(width) * 4u;
  if (stride < row_bytes) return false;

  rgba.resize(row_bytes * static_cast<std::size_t>(height));
  for (int y = 0; y < height; ++y) {
    const uint8_t* src = pixels + static_cast<std::size_t>(y) * stride;
    uint8_t* dst = rgba.data() + static_cast<std::size_t>(y) * row_bytes;
    for (int x = 0; x < width; ++x) {
      const std::size_t index = static_cast<std::size_t>(x) * 4u;
      const uint8_t alpha = src[index + 3];
      // Memory order is B, G, R, A; the wire order is R, G, B, A.
      dst[index + 0] = unpremultiply(src[index + 2], alpha);
      dst[index + 1] = unpremultiply(src[index + 1], alpha);
      dst[index + 2] = unpremultiply(src[index + 0], alpha);
      dst[index + 3] = alpha;
    }
  }
  return true;
}

uint32_t cursor_shape_serial(const uint8_t* rgba, std::size_t bytes,
                             uint16_t width, uint16_t height, uint16_t hotspot_x,
                             uint16_t hotspot_y) {
  uint32_t hash = 2166136261u;  // FNV-1a 32-bit offset basis
  hash_u16(hash, width);
  hash_u16(hash, height);
  hash_u16(hash, hotspot_x);
  hash_u16(hash, hotspot_y);
  if (rgba != nullptr && bytes > 0) hash_bytes(hash, rgba, bytes);
  // Never hand out 0: the page treats a missing serial as "no shape yet".
  return hash == 0u ? 1u : hash;
}

uint32_t blank_cursor_shape(uint16_t& width, uint16_t& height,
                            uint16_t& hotspot_x, uint16_t& hotspot_y,
                            std::vector<uint8_t>& rgba) {
  width = 1;
  height = 1;
  hotspot_x = 0;
  hotspot_y = 0;
  rgba.assign(4, 0);
  return cursor_shape_serial(rgba.data(), rgba.size(), width, height,
                             hotspot_x, hotspot_y);
}

}  // namespace molink
