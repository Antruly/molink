#pragma once

#include <cstddef>
#include <type_traits>
#include <utility>

#include "transport/relay_write_budget.h"
#include "transport/session_transport.h"

namespace molink {

/// Does this libuvcpp release expose the pending send bytes? The prebuilt
/// archives still shipped to the release packages have no such accessor on
/// the h2/h3 WebSocket connections, and the code has to compile against them
/// too, so the backlog is only tracked where the queue can be read (and stays
/// 0 elsewhere, exactly as before).
template <typename Connection, typename = void>
struct exposes_pending_send_bytes : std::false_type {};
template <typename Connection>
struct exposes_pending_send_bytes<
    Connection,
    std::void_t<decltype(std::declval<const Connection&>()
                             .pending_send_bytes())>> : std::true_type {};

/// Read the connection's queued bytes where the libuvcpp in use knows how.
/// Written as a template so the accessor is only instantiated on releases
/// that have it.
template <typename Connection>
std::size_t connection_pending_send_bytes(const Connection& conn) {
  if constexpr (exposes_pending_send_bytes<Connection>::value) {
    return conn.pending_send_bytes();
  } else {
    (void)conn;
    return 0;
  }
}

/// What a websocket writer should do with one message.
enum class ws_write_action {
  /// There is room; put the message on the connection.
  accept,
  /// Video past its share: drop the frame and keep the link up (the viewer
  /// asks for a fresh keyframe).
  drop_video,
  /// File chunk past its share: refuse it so the pull loop retries the same
  /// offset.
  refuse_file,
  /// A reliable control/audio message cannot fit even the whole window: the
  /// peer stopped reading, close the session.
  close_policy,
};

/// Admits one message into a websocket writer holding @p pending bytes, on
/// the shared websocket window (640 KiB, 128 KiB control reserve, 256 KiB
/// file share). The h1, h2 (RFC 8441 extended CONNECT) and h3 (RFC 9220)
/// writers all pass through here so their channel shares stay identical:
/// control and audio may use the whole window, files stop at window minus
/// reserve, video also leaves the file share free, and a single video frame
/// larger than its share still goes out on an empty queue.
inline ws_write_action ws_write_admit(transport_channel channel,
                                      std::size_t len, std::size_t pending) {
  if (relay_write_fits(channel, len, pending, kRelayWebSocketWindowBytes,
                       kRelayWebSocketReserveBytes,
                       kRelayWebSocketFileShareBytes)) {
    return ws_write_action::accept;
  }
  if (channel == transport_channel::video) {
    return ws_write_action::drop_video;
  }
  if (channel == transport_channel::file) {
    return ws_write_action::refuse_file;
  }
  return ws_write_action::close_policy;
}

}  // namespace molink
