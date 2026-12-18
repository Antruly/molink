#pragma once

#include <cstddef>

#include "transport/session_transport.h"

namespace molink {

/// Default part of the TCP backlog kept for control/audio: a reliable
/// message still fits while bulk traffic is draining.
inline constexpr std::size_t kTcpControlReserveBytes = 256u * 1024u;

/// Default part of the TCP backlog kept out of video's reach, so one file
/// chunk (256 KiB) still fits while video saturates the link. Matches the
/// QUIC stream window and the relay / websocket writers.
inline constexpr std::size_t kTcpFileShareBytes = 256u * 1024u;

/// What a bounded TCP write queue does with one packet.
enum class tcp_backlog_action {
  /// There is room; queue and write it.
  accept,
  /// The queue is full and this is a video frame. The frame is obsolete by the
  /// time the backlog drains, so drop it and keep the link up. The caller
  /// treats the refusal as local backpressure and asks for a keyframe.
  drop_video,
  /// The queue is full and this packet is not video (control, audio, file).
  /// Those are reliable: if even they cannot be queued the peer is not reading
  /// at all, which is a genuine link failure.
  fail_link,
};

/// Admits one packet into a queue holding @p queued bytes, bounded by
/// @p limit. Video is the only channel that may be discarded: dropping a
/// control or file message would corrupt the session rather than delay it.
///
/// The limit is split the same way as the other bounded writers (relay,
/// websocket, QUIC stream): control and audio may use the whole window,
/// files keep @p reserved bytes free of video's reach, and video also leaves
/// @p file_share for the file channel. Senders try video before file, so
/// without that share video refills every freed slot and a file transfer
/// crawls on the leftovers (or dies when the queue looks full).
inline tcp_backlog_action tcp_backlog_admit(
    transport_channel channel, std::size_t queued, std::size_t len,
    std::size_t limit, std::size_t reserved = kTcpControlReserveBytes,
    std::size_t file_share = kTcpFileShareBytes) {
  const bool latency_sensitive = channel == transport_channel::control ||
                                 channel == transport_channel::audio;
  std::size_t slice = limit;
  if (!latency_sensitive) {
    slice = slice > reserved ? slice - reserved : 0;
    if (channel == transport_channel::video && file_share > 0) {
      slice = slice > file_share ? slice - file_share : 0;
    }
  }
  if (len > limit) {
    return channel == transport_channel::video ? tcp_backlog_action::drop_video
                                               : tcp_backlog_action::fail_link;
  }
  if (len > slice) {
    // A single video frame larger than its slice still goes out when nothing
    // else is queued (the lossless-keyframe rule the other writers use); a
    // reliable message never bypasses its share.
    if (channel == transport_channel::video && queued == 0) {
      return tcp_backlog_action::accept;
    }
    return channel == transport_channel::video ? tcp_backlog_action::drop_video
                                               : tcp_backlog_action::fail_link;
  }
  if (queued <= slice && len <= slice - queued) {
    return tcp_backlog_action::accept;
  }
  return channel == transport_channel::video ? tcp_backlog_action::drop_video
                                             : tcp_backlog_action::fail_link;
}

}  // namespace molink
