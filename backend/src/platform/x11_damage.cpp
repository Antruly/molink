#include "platform/x11_damage.h"

#if MOLINK_HAVE_X11 && MOLINK_HAVE_XCB_DAMAGE

#include <xcb/damage.h>
#include <xcb/xcb.h>

#include <cstdlib>

namespace molink {
namespace {

xcb_connection_t* as_connection(void* connection) {
  return static_cast<xcb_connection_t*>(connection);
}

}  // namespace

x11_damage_watch::~x11_damage_watch() { close(); }

bool x11_damage_watch::open(const char* display_name, uint32_t root,
                            std::string& err) {
  close();
  int screen = 0;
  xcb_connection_t* connection = xcb_connect(display_name, &screen);
  if (connection == nullptr) {
    err = "xcb_connect ran out of memory";
    return false;
  }
  const int connection_error = xcb_connection_has_error(connection);
  if (connection_error != 0) {
    err = "xcb_connect failed (" + std::to_string(connection_error) + ")";
    xcb_disconnect(connection);
    return false;
  }

  const xcb_query_extension_reply_t* extension =
      xcb_get_extension_data(connection, &xcb_damage_id);
  if (extension == nullptr || extension->present == 0) {
    err = "this X server has no DAMAGE extension";
    xcb_disconnect(connection);
    return false;
  }

  xcb_damage_query_version_reply_t* version =
      xcb_damage_query_version_reply(
          connection, xcb_damage_query_version(connection, 1, 1), nullptr);
  const bool supported = version != nullptr && version->major_version >= 1;
  if (version != nullptr) std::free(version);
  if (!supported) {
    err = "DAMAGE 1.0 or newer is required";
    xcb_disconnect(connection);
    return false;
  }

  // A second connection may land on another screen of a multi-screen server;
  // subscribing there would watch a window the capture loop never reads.
  bool same_root = false;
  for (xcb_screen_iterator_t screen_it =
           xcb_setup_roots_iterator(xcb_get_setup(connection));
       screen_it.rem > 0; xcb_screen_next(&screen_it)) {
    if (screen_it.data != nullptr && screen_it.data->root == root) {
      same_root = true;
      break;
    }
  }
  if (!same_root) {
    err = "the damage connection reached a different root window";
    xcb_disconnect(connection);
    return false;
  }

  const uint32_t damage = xcb_generate_id(connection);
  // BOUNDING_BOX rather than NON_EMPTY: the empty/non-empty transition only
  // says *that* something changed, and reports the whole window as the area,
  // which leaves nothing for the capture loop to read partially. The bounding
  // box level reports the smallest rectangle covering what changed, still as
  // one event per change rather than one per drawing operation.
  const xcb_void_cookie_t cookie = xcb_damage_create_checked(
      connection, damage, root, XCB_DAMAGE_REPORT_LEVEL_BOUNDING_BOX);
  xcb_generic_error_t* error = xcb_request_check(connection, cookie);
  if (error != nullptr) {
    err = "the X server refused the damage subscription (error " +
          std::to_string(error->error_code) + ")";
    std::free(error);
    xcb_disconnect(connection);
    return false;
  }

  connection_ = connection;
  damage_ = damage;
  event_base_ = extension->first_event;
  return true;
}

void x11_damage_watch::close() {
  if (connection_ == nullptr) return;
  xcb_connection_t* connection = as_connection(connection_);
  if (damage_ != 0) xcb_damage_destroy(connection, damage_);
  xcb_disconnect(connection);
  connection_ = nullptr;
  damage_ = 0;
  event_base_ = 0;
}

bool x11_damage_watch::take_damage(damage_rect& region, uint32_t* reported) {
  if (connection_ == nullptr) return false;
  xcb_connection_t* connection = as_connection(connection_);

  bool dirty = false;
  xcb_generic_event_t* event = nullptr;
  while ((event = xcb_poll_for_event(connection)) != nullptr) {
    if ((event->response_type & 0x7f) ==
        static_cast<uint8_t>(event_base_ + XCB_DAMAGE_NOTIFY)) {
      dirty = true;
      // The reported area is what moved in the root; the subscription runs at
      // the bounding-box level, so the union of the events is exactly what has
      // to be re-read. Each event carries the area damaged since the last
      // subtract, so a second event in the same poll covers the first one too:
      // the union is right, and the count says whether the gap between the
      // changes is what forced the read to cover it.
      const auto* notify =
          reinterpret_cast<const xcb_damage_notify_event_t*>(event);
      region = merge_damage(region, damage_rect{notify->area.x, notify->area.y,
                                                notify->area.width,
                                                notify->area.height});
      if (reported != nullptr) ++*reported;
    }
    std::free(event);
  }

  // A dead socket must not look like a desktop that never changes: close and
  // let the caller fall back to its timer.
  if (xcb_connection_has_error(connection) != 0) {
    close();
    return dirty;
  }
  if (!dirty) return false;

  // Subtracting the whole region (no repair, no parts) empties it, so the
  // next change is reported again.
  xcb_damage_subtract(connection, damage_, XCB_NONE, XCB_NONE);
  xcb_flush(connection);
  return true;
}

}  // namespace molink

#else

namespace molink {

x11_damage_watch::~x11_damage_watch() = default;

bool x11_damage_watch::open(const char*, uint32_t, std::string& err) {
  err = "the DAMAGE watch is not built into this core";
  return false;
}

void x11_damage_watch::close() {}

bool x11_damage_watch::take_damage(damage_rect&, uint32_t*) { return false; }

}  // namespace molink

#endif
