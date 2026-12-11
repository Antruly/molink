#include "capture/macos_cursor.h"

#if defined(__APPLE__)

#import <AppKit/AppKit.h>

#include <CoreGraphics/CoreGraphics.h>

#include <algorithm>
#include <cmath>
#include <vector>

#include "capture/cursor_pixels.h"

namespace molink {
namespace {

// A cursor is a handful of pixels; anything larger is not a cursor and would
// only cost memory on the wire.
constexpr std::size_t kMaxCursorEdge = 256;

bool draw_cursor_shape(NSCursor* cursor, cursor_snapshot& out) {
  NSImage* image = [cursor image];
  if (image == nil) return false;
  const NSSize points = [image size];
  if (points.width <= 0 || points.height <= 0) return false;

  NSRect proposed = NSMakeRect(0, 0, points.width, points.height);
  CGImageRef cg =
      [image CGImageForProposedRect:&proposed context:nil hints:nil];
  if (cg == nullptr) return false;
  const std::size_t width = CGImageGetWidth(cg);
  const std::size_t height = CGImageGetHeight(cg);
  if (width == 0 || height == 0 || width > kMaxCursorEdge ||
      height > kMaxCursorEdge) {
    return false;
  }

  const std::size_t stride = width * 4;
  std::vector<uint8_t> bgra(stride * height);
  CGColorSpaceRef space = CGColorSpaceCreateDeviceRGB();
  if (space == nullptr) return false;
  CGContextRef ctx = CGBitmapContextCreate(
      bgra.data(), width, height, 8, stride, space,
      kCGBitmapByteOrder32Little | kCGImageAlphaPremultipliedFirst);
  CGColorSpaceRelease(space);
  if (ctx == nullptr) return false;
  // Transparent background: a cursor's image carries its own alpha and the
  // context starts as uninitialised memory.
  CGContextClearRect(ctx, CGRectMake(0, 0, width, height));
  CGContextDrawImage(ctx, CGRectMake(0, 0, width, height), cg);
  CGContextRelease(ctx);
  // CGImageForProposedRect hands out an image owned by the NSImage.

  if (!rgba_from_premultiplied_bgra(bgra.data(), static_cast<int>(width),
                                    static_cast<int>(height), stride,
                                    out.rgba)) {
    return false;
  }
  out.width = static_cast<uint16_t>(width);
  out.height = static_cast<uint16_t>(height);

  // The hotspot is in points; the bitmap may be 2x on a Retina display.
  const NSPoint hotspot = [cursor hotSpot];
  const double scale_x = static_cast<double>(width) / points.width;
  const double scale_y = static_cast<double>(height) / points.height;
  const int hot_x = static_cast<int>(std::lround(hotspot.x * scale_x));
  const int hot_y = static_cast<int>(std::lround(hotspot.y * scale_y));
  out.hotspot_x = static_cast<uint16_t>(
      std::clamp(hot_x, 0, static_cast<int>(width) - 1));
  out.hotspot_y = static_cast<uint16_t>(
      std::clamp(hot_y, 0, static_cast<int>(height) - 1));
  out.serial = cursor_shape_serial(
      out.rgba.data(), out.rgba.size(), out.width, out.height, out.hotspot_x,
      out.hotspot_y);
  out.valid = false;
  return true;
}

}  // namespace

bool macos_cursor_shape(cursor_snapshot& out) {
  @autoreleasepool {
    NSCursor* cursor = [NSCursor currentSystemCursor];
    if (cursor == nil) cursor = [NSCursor arrowCursor];
    if (cursor == nil) return false;
    return draw_cursor_shape(cursor, out);
  }
}

bool macos_pointer_location(double& x, double& y) {
  CGEventRef event = CGEventCreate(nullptr);
  if (event == nullptr) return false;
  const CGPoint location = CGEventGetLocation(event);
  CFRelease(event);
  x = location.x;
  y = location.y;
  return true;
}

}  // namespace molink

#endif  // __APPLE__
