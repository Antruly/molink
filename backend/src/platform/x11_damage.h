#pragma once

#include <cstdint>
#include <string>

#include "platform/damage_region.h"

namespace molink {

/// Watches the root window for damage over a connection of its own.
///
/// 0.12.311 stopped reading X11 events on the capture connection: libX11's
/// event loop drove the sequence-number assertion from issue #628. The price
/// was that the capture thread grabs the whole screen on every sampling slot
/// even when nothing moved. This class puts the damage subscription back
/// without libX11 in the path -- it connects with libxcb, keeps its own
/// socket, and only ever polls extension events, so the capture Display stays
/// a pure request/reply connection.
///
/// Ownership: created, polled and closed by the capture thread. Not
/// thread-safe, and deliberately so -- one extra connection is enough for a
/// whole-screen subscription, and sharing it would put another thread back
/// into the event queue.
class x11_damage_watch {
 public:
  x11_damage_watch() = default;
  ~x11_damage_watch();

  x11_damage_watch(const x11_damage_watch&) = delete;
  x11_damage_watch& operator=(const x11_damage_watch&) = delete;

  /// Connects, checks that the DAMAGE extension is there, and subscribes to
  /// changes on @p root. @p display_name follows `XOpenDisplay` (nullptr
  /// means `DISPLAY`). On failure the watch stays closed, @p err says why, and
  /// the caller keeps sampling on its timer.
  bool open(const char* display_name, uint32_t root, std::string& err);
  void close();

  /// True once open() has subscribed successfully.
  bool available() const { return connection_ != nullptr; }

  /// Polls for damage. Returns true when the server reported a change since
  /// the previous call, and in that case leaves the union of every notified
  /// rectangle in @p region (screen coordinates, not yet clipped to the
  /// screen). The subscription runs at the bounding-box level, so a change
  /// carries the rectangle that covers it and the capture loop can read just
  /// that. When @p reported is not null it receives how many rectangles the
  /// server named -- X11 answers with one cumulative box per event, so the
  /// count says whether the union is one change or several changes far apart
  /// whose box covers the gap between them. The server-side region is cleared
  /// before returning, so the caller should read the screen right after this
  /// call: anything that changes later arrives as a fresh event. Never blocks.
  bool take_damage(damage_rect& region, uint32_t* reported = nullptr);

  /// True when the server reported damage since the previous call. Never
  /// blocks: one poll of the socket, then the region is cleared so the next
  /// change produces a fresh event.
  bool take_dirty() {
    damage_rect ignored;
    return take_damage(ignored);
  }

 private:
  void* connection_ = nullptr;  ///< xcb_connection_t*, kept out of the header
  uint32_t damage_ = 0;
  uint8_t event_base_ = 0;
};

}  // namespace molink
