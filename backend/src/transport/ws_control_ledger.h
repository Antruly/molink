#pragma once

#include <cstddef>
#include <deque>

namespace molink {

/// Wire bytes of one unmasked, single-frame WebSocket message (RFC 8441 §5:
/// h2/h3 websocket frames are not masked in either direction).
inline std::size_t ws_unmasked_frame_bytes(std::size_t payload_bytes) {
  std::size_t wire = 2 + payload_bytes;
  if (payload_bytes >= 126) wire += (payload_bytes > 0xFFFF) ? 8 : 2;
  return wire;
}

/// Control bytes queued on a websocket writer that has no per-message write
/// completion callback (the libuvcpp h2/h3/framework websocket connections only
/// expose `pending_send_bytes()`). The writer records every message it handed
/// to the connection together with its wire size and its control payload size;
/// `control_backlog()` then takes the newest messages whose wire bytes add up
/// to what the connection still has pending. A websocket send queue is FIFO,
/// so the pending bytes are the tail of what was recorded: frames that already
/// left the queue are dropped from the front.
class ws_control_ledger {
 public:
  /// Record one accepted message. @p wire_bytes is its frame size on the wire;
  /// @p control_bytes is the control payload it carries (0 for video, audio and
  /// file messages).
  void record(std::size_t wire_bytes, std::size_t control_bytes) {
    if (wire_bytes == 0) return;
    // Bound the bookkeeping if nobody reads the backlog for a long time: the
    // oldest entry is the most likely to have already left the queue.
    constexpr std::size_t kMaxEntries = 4096;
    while (entries_.size() >= kMaxEntries) {
      total_wire_ -= entries_.front().wire;
      entries_.pop_front();
    }
    entries_.push_back({wire_bytes, control_bytes});
    total_wire_ += wire_bytes;
  }

  void clear() const {
    entries_.clear();
    total_wire_ = 0;
  }

  /// Control bytes among the recorded messages still waiting in the connection
  /// whose queued wire bytes are @p pending_wire_bytes.
  std::size_t control_backlog(std::size_t pending_wire_bytes) const {
    if (pending_wire_bytes == 0) {
      clear();
      return 0;
    }
    // Once a frame is fully covered by the bytes that already left the queue,
    // forget it. A frame half way out stays counted: its control payload is
    // still partly queued.
    while (!entries_.empty() && total_wire_ > pending_wire_bytes) {
      const entry& front = entries_.front();
      if (total_wire_ - front.wire < pending_wire_bytes) break;
      total_wire_ -= front.wire;
      entries_.pop_front();
    }
    std::size_t control = 0;
    for (const entry& e : entries_) control += e.control;
    return control;
  }

 private:
  struct entry {
    std::size_t wire;
    std::size_t control;
  };
  mutable std::deque<entry> entries_;
  mutable std::size_t total_wire_ = 0;
};

}  // namespace molink
