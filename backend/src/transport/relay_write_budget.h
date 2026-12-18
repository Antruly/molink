#pragma once

#include <cstddef>

#include "protocol/frame_packet.h"
#include "transport/session_transport.h"

namespace molink {

/// Shared write window of the raw-stream relay queues (`relay_stream_transport`
/// for TCP and `quic_relay_transport` for QUIC). One queue carries every
/// channel of the session, so the split matches the direct writers: control
/// and audio may use the whole window, files keep the last 256 KiB free of
/// video's reach so one file chunk still fits while video saturates the link.
inline constexpr std::size_t kRelayStreamBacklogBytes = 8u * 1024u * 1024u;
inline constexpr std::size_t kRelayStreamReserveBytes = 256u * 1024u;
inline constexpr std::size_t kRelayStreamFileShareBytes = 256u * 1024u;
/// File share of the WebSocket writers (the direct `ws_transport` session and
/// the 1 MiB WebSocket relay). Same 256 KiB file share as the direct TCP /
/// QUIC / stream writers so one file chunk fits while video saturates the link.
inline constexpr std::size_t kRelayWebSocketFileShareBytes = 256u * 1024u;
/// Direct WebSocket writer window (`ws_transport`). A websocket write queue
/// holds whole messages, so it passes a tighter latency budget than the relay
/// writer: control and audio keep a 128 KiB reserve, video stops at the remaining
/// 256 KiB (about one keyframe), and the 256 KiB file share is carved out of
/// video's reach so one file chunk still fits while video saturates the link.
/// Control and audio may use the whole window.
inline constexpr std::size_t kRelayWebSocketWindowBytes = 640u * 1024u;
inline constexpr std::size_t kRelayWebSocketReserveBytes = 128u * 1024u;

// Leave space for control/audio on a shared TCP write queue. A legal video
// frame larger than the normal window is allowed only with no writes pending;
// otherwise a large lossless baseline would remain at the queue head forever.
//
// The window is a latency budget, not a bandwidth one: every byte already in
// the queue is a message the peer has not read yet, so a control message sent
// now waits behind all of it. A websocket connection (which queues whole
// messages inside libuvcpp) therefore passes a tighter window than the relay
// writer, whose own queue drains into the socket in bulk.
//
// `file_share` carves part of the bulk window out of video's reach so a file
// transfer keeps in-flight headroom even while video saturates the link. The
// scheduler tries video before file in every drain round; without this reserve
// video refills each freed slot first and the file crawls on the leftovers.
inline bool relay_write_fits(transport_channel channel, std::size_t size,
                             std::size_t inflight,
                             std::size_t window = 1024 * 1024,
                             std::size_t reserved = 256 * 1024,
                             std::size_t file_share = 0) {
  constexpr std::size_t max_packet =
      protocol::kMaxPayloadBytes + protocol::kPacketHeaderSize;
  if (size > max_packet) return false;
  const bool latency_sensitive = channel == transport_channel::control ||
                                 channel == transport_channel::audio;
  std::size_t limit = latency_sensitive
                          ? window
                          : (window > reserved ? window - reserved : 0);
  if (!latency_sensitive && channel == transport_channel::video &&
      file_share > 0) {
    limit = limit > file_share ? limit - file_share : 0;
  }
  if (size > limit) {
    return channel == transport_channel::video && inflight == 0;
  }
  return inflight <= limit && size <= limit - inflight;
}

}  // namespace molink
