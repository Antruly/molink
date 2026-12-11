#pragma once

#include "capture/capture.h"

namespace molink {

/// Reads the system cursor shape into `out` (size, hotspot, non-premultiplied
/// RGBA, serial). The position and validity are left for the capture loop,
/// which is the only place that knows which display is being captured.
///
/// The shape is taken from `NSCursor.currentSystemCursor` rather than the
/// application's own cursor: a viewer is looking at the desktop, so the shape
/// has to be the one the desktop would show, not the one our app set. Callers
/// run on the capture thread without an event loop, so the implementation
/// owns an autorelease pool and must be called from one thread at a time.
///
/// Returns false when AppKit has no image for the cursor (a headless session
/// without a window server, or a shape with no representations).
bool macos_cursor_shape(cursor_snapshot& out);

/// Pointer position in global display points with the top-left origin of the
/// primary display, the same space CGDisplayBounds reports. Returns false when
/// the event source cannot be created.
bool macos_pointer_location(double& x, double& y);

}  // namespace molink
