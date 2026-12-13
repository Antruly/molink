#pragma once

#include <algorithm>
#include <cstdint>
#include <cstring>

namespace molink {

/// A rectangle in screen pixels: top-left corner plus extent. A zero or
/// negative extent means "no area", which is what an empty damage
/// accumulator and a fully clipped rect both look like.
struct damage_rect {
  int x = 0;
  int y = 0;
  int width = 0;
  int height = 0;

  bool empty() const { return width <= 0 || height <= 0; }

  int64_t area() const {
    return empty() ? 0 : static_cast<int64_t>(width) * height;
  }
};

/// Smallest rectangle covering both inputs. An empty input contributes
/// nothing, so folding a fresh damage event into an empty accumulator is a
/// plain copy.
inline damage_rect merge_damage(damage_rect a, damage_rect b) {
  if (a.empty()) return b;
  if (b.empty()) return a;
  const int left = std::min(a.x, b.x);
  const int top = std::min(a.y, b.y);
  const int right = std::max(a.x + a.width, b.x + b.width);
  const int bottom = std::max(a.y + a.height, b.y + b.height);
  return damage_rect{left, top, right - left, bottom - top};
}

/// Clips @p r to a screen_w x screen_h screen. Empty when nothing is left.
inline damage_rect clamp_damage(damage_rect r, int screen_w, int screen_h) {
  if (r.empty() || screen_w <= 0 || screen_h <= 0) return damage_rect{};
  const int left = std::max(r.x, 0);
  const int top = std::max(r.y, 0);
  const int right = std::min(r.x + r.width, screen_w);
  const int bottom = std::min(r.y + r.height, screen_h);
  if (right <= left || bottom <= top) return damage_rect{};
  return damage_rect{left, top, right - left, bottom - top};
}

/// A partial read is an XGetImage over just the damaged rectangle, while the
/// full read goes through shared memory: the partial one pays per pixel over
/// the socket, the full one pays a fixed per-pixel price over 8 MB. Reading
/// an eighth of the screen or less is clearly cheaper than a full read; above
/// that the shared-memory path wins, so the caller reads the whole screen and
/// keeps the damage information for nothing more than the decision.
constexpr int64_t kPartialGrabAreaDivisor = 8;

inline bool partial_grab_worthwhile(damage_rect r, int screen_w,
                                    int screen_h) {
  if (r.empty() || screen_w <= 0 || screen_h <= 0) return false;
  const int64_t screen = static_cast<int64_t>(screen_w) * screen_h;
  return r.area() * kPartialGrabAreaDivisor <= screen;
}

/// Counts the tiles of @p tile pixels that overlap @p r on a
/// screen_w x screen_h screen. These are exactly the tiles
/// build_changed_tiles() compares when it is handed the same rectangle as its
/// dirty limit, so the number says how much of the per-frame diff a
/// damage-driven read actually paid for.
inline uint32_t tiles_overlapping(damage_rect r, int screen_w, int screen_h,
                                  int tile) {
  if (tile <= 0) return 0;
  const damage_rect c = clamp_damage(r, screen_w, screen_h);
  if (c.empty()) return 0;
  const uint32_t t = static_cast<uint32_t>(tile);
  const uint32_t first_col = static_cast<uint32_t>(c.x) / t;
  const uint32_t last_col = static_cast<uint32_t>(c.x + c.width - 1) / t;
  const uint32_t first_row = static_cast<uint32_t>(c.y) / t;
  const uint32_t last_row = static_cast<uint32_t>(c.y + c.height - 1) / t;
  return (last_col - first_col + 1) * (last_row - first_row + 1);
}

/// Total tiles on a screen, i.e. what a frame with no damage limit compares.
inline uint32_t total_tiles(int screen_w, int screen_h, int tile) {
  if (screen_w <= 0 || screen_h <= 0 || tile <= 0) return 0;
  const uint32_t t = static_cast<uint32_t>(tile);
  return ((static_cast<uint32_t>(screen_w) + t - 1) / t) *
         ((static_cast<uint32_t>(screen_h) + t - 1) / t);
}

/// Copies a tightly packed BGRA patch into the full BGRA frame at @p r. The
/// patch holds `r.width` x `r.height` pixels; anything that would fall
/// outside the frame is dropped, so a race with a screen resize cannot walk
/// off the buffer.
inline void compose_damage(uint8_t* frame, int frame_w, int frame_h,
                           const uint8_t* patch, damage_rect r) {
  if (frame == nullptr || patch == nullptr || r.empty()) return;
  if (frame_w <= 0 || frame_h <= 0 || r.x < 0 || r.y < 0) return;
  const int cols = std::min(r.width, frame_w - r.x);
  const int rows = std::min(r.height, frame_h - r.y);
  if (cols <= 0 || rows <= 0) return;
  const std::size_t row_bytes = static_cast<std::size_t>(cols) * 4;
  for (int row = 0; row < rows; ++row) {
    uint8_t* dst = frame +
                   (static_cast<std::size_t>(r.y + row) * frame_w + r.x) * 4;
    const uint8_t* src =
        patch + static_cast<std::size_t>(row) * r.width * 4;
    std::memcpy(dst, src, row_bytes);
  }
}

}  // namespace molink
