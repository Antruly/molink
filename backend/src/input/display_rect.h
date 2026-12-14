#pragma once

#include <algorithm>
#include <cmath>

namespace molink {

/// Remembers the rectangle last handed to the input injector.
///
/// The capture reports the monitor geometry, which changes when the host
/// switches resolution or rearranges displays. The injector must follow it or
/// every click lands at the old offset. Keeping the comparison pure makes the
/// "only update when it really moved" rule testable without an X server.
class display_rect_state {
 public:
  struct rect {
    int x = 0;
    int y = 0;
    int width = 0;
    int height = 0;

    bool operator==(const rect& other) const {
      return x == other.x && y == other.y && width == other.width &&
             height == other.height;
    }
  };

  /// Returns true when @p width x @p height at (@p x, @p y) differs from the
  /// rectangle already remembered. A non-positive size is ignored (the capture
  /// may not have a frame yet).
  bool update(int x, int y, int width, int height) {
    if (width <= 0 || height <= 0) return false;
    const rect next{x, y, width, height};
    if (has_rect_ && next == rect_) return false;
    rect_ = next;
    has_rect_ = true;
    return true;
  }

  bool has_rect() const { return has_rect_; }
  const rect& current() const { return rect_; }

 private:
  rect rect_{};
  bool has_rect_ = false;
};

/// A pointer step in the host's input units.
struct relative_delta {
  int dx = 0;
  int dy = 0;
};

/// Turns a viewer's relative pointer step into the host's input units.
///
/// The viewer reports the step as a fraction of the displayed picture
/// (`1.0` = the whole width), the same normalization `move` uses, so the
/// number means the same thing whatever the capture resolution and whatever
/// display the remote view shows. One event is clamped to
/// @c kMaxRelativeUnits so a hostile client cannot teleport the host cursor
/// across a wall of monitors in a single message; a real gesture stays far
/// below the limit (a 4K-wide display moves 1/3840 of its width per pixel).
///
/// A non-positive display size means "nothing known yet" and yields a zero
/// step, which the injectors treat as a no-op rather than an error.
inline relative_delta scale_relative(double fx, double fy, int width,
                                     int height) {
  constexpr double kMaxRelativeUnits = 4096.0;
  relative_delta out;
  if (width <= 0 || height <= 0) return out;
  const double dx = fx * static_cast<double>(width);
  const double dy = fy * static_cast<double>(height);
  out.dx = static_cast<int>(std::lround(std::clamp(dx, -kMaxRelativeUnits,
                                                   kMaxRelativeUnits)));
  out.dy = static_cast<int>(std::lround(std::clamp(dy, -kMaxRelativeUnits,
                                                   kMaxRelativeUnits)));
  return out;
}

}  // namespace molink
