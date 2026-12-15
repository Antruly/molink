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

/// The largest step one message may carry, in the host's input units.
///
/// A real gesture stays far below it (a 4K-wide display moves 1/3840 of its
/// width per pixel); the limit is what stops a hostile client from teleporting
/// the host cursor across a wall of monitors in a single message.
inline constexpr double kMaxRelativeUnits = 4096.0;

/// Turns a viewer's relative pointer step into the host's input units.
///
/// The viewer reports the step as a fraction of the displayed picture
/// (`1.0` = the whole width), the same normalization `move` uses, so the
/// number means the same thing whatever the capture resolution and whatever
/// display the remote view shows. One event is clamped to @c kMaxRelativeUnits
/// so a hostile client cannot teleport the host cursor across a wall of
/// monitors in a single message.
///
/// A non-positive display size means "nothing known yet" and yields a zero
/// step, which the injectors treat as a no-op rather than an error.
inline relative_delta scale_relative(double fx, double fy, int width,
                                     int height) {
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

/// Carries the sub-pixel rest of a viewer's steps into the next message.
///
/// A locked page reports its motion as a fraction of the picture it shows, so
/// a picture that is drawn larger than the host display -- a phone showing a
/// small host, a zoomed window, a 3x-scaled browser surface -- turns one
/// renderer pixel into a fraction of a host pixel. Rounding every message on
/// its own then rounds the whole gesture away: sixty steps of a third of a
/// pixel leave the host pointer exactly where it was while the user is moving
/// the mouse, which reads as a remote cursor that stopped following.
///
/// Keeping the rest here makes the sum of the steps the thing that moves the
/// pointer, which is what the hand did; the error at any moment stays below
/// half a pixel instead of accumulating into nothing.
///
/// One instance belongs to one injector: the rest is a property of the host
/// pointer, not of a viewer, and an absolute `move` clears it because the
/// pointer has been put somewhere on purpose.
class relative_carry {
 public:
  relative_delta step(double fx, double fy, int width, int height) {
    relative_delta out;
    if (width <= 0 || height <= 0) return out;
    const double want_dx = std::clamp(
        fx * static_cast<double>(width) + rest_x_, -kMaxRelativeUnits,
        kMaxRelativeUnits);
    const double want_dy = std::clamp(
        fy * static_cast<double>(height) + rest_y_, -kMaxRelativeUnits,
        kMaxRelativeUnits);
    out.dx = static_cast<int>(std::lround(want_dx));
    out.dy = static_cast<int>(std::lround(want_dy));
    rest_x_ = want_dx - static_cast<double>(out.dx);
    rest_y_ = want_dy - static_cast<double>(out.dy);
    return out;
  }

  /// Forgets the rest: the pointer was placed, not moved, so whatever part of
  /// the last gesture had not become a pixel yet belongs to a place the
  /// pointer has left.
  void reset() {
    rest_x_ = 0.0;
    rest_y_ = 0.0;
  }

  double rest_x() const { return rest_x_; }
  double rest_y() const { return rest_y_; }

 private:
  double rest_x_ = 0.0;
  double rest_y_ = 0.0;
};

}  // namespace molink
