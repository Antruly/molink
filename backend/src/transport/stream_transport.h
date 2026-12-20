#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <functional>
#include <string>
#include <vector>

#include "transport/session_transport.h"

namespace molink {

/// A session transport over one reliable byte stream (a QUIC stream or a TCP
/// connection). MOLINK packets are self-delimiting, so the stream carries one
/// packet after another. JSON control messages (hello/welcome/input) are
/// wrapped in a `packet_type::control` packet; everything else is forwarded as
/// the whole MOLK packet, exactly like the WebSocket and ICE transports.
///
/// The `protocol` argument is only the label the welcome and the toolbar
/// report ("quic" or "tcp"); the framing is identical.
///
/// A bounded transport (QUIC) passes `max_inflight` and calls note_write()
/// once per completed write. Without the bound the underlying QUIC queue
/// grows without limit: a viewer that pulls a file faster than the network
/// drains it makes the host buffer the whole file in memory.
///
/// The control channel is different from video and files: terminal output,
/// clipboard sync and open/exit notices are a reliable byte stream, and a
/// viewer that never sees a byte renders a hole. When the window is full a
/// control packet is therefore queued here and written as completions free
/// space, in order, instead of being refused. Video is dropped (stale frames
/// are worthless) and files are refused (the pull loop retries the same
/// offset), so the queue cannot be starved by either.
class stream_transport final : public session_transport {
 public:
  /// Writes bytes to the stream; false when the stream is gone.
  using write_fn = std::function<bool(const uint8_t* data, std::size_t len)>;
  /// A writer that also sees the logical channel, so a bounded path (the
  /// direct TCP proxy) can drop video without touching reliable traffic.
  using channel_write_fn =
      std::function<bool(transport_channel channel, const uint8_t* data,
                         std::size_t len)>;
  using close_fn = std::function<void(int code, const std::string& reason)>;

  /// No in-flight budget: the historical behaviour, kept for TCP and the
  /// in-process writers.
  static constexpr std::size_t kUnbounded = 0;

  /// Most control bytes held for a full window before the session is ended.
  /// Two windows' worth covers a stalled terminal or clipboard burst; past it
  /// the peer has stopped reading altogether and losing the bytes silently
  /// would be worse than closing with a reason.
  static constexpr std::size_t kControlBacklogBytes = 16u * 1024u * 1024u;

  /// Part of a bounded window kept for the latency-sensitive channels
  /// (control, audio), so a reliable message still fits while bulk traffic is
  /// draining. Mirrors the relay writer's reserve.
  static constexpr std::size_t kControlReserveBytes = 256u * 1024u;

  /// Part of a bounded window kept out of video's reach, so a file chunk
  /// (256 KiB) still fits when video saturates the link.
  static constexpr std::size_t kFileShareBytes = 256u * 1024u;

  stream_transport(write_fn write, close_fn close,
                   const char* protocol = "quic",
                   std::string peer_ip = std::string(),
                   unsigned int peer_port = 0,
                   std::size_t max_inflight = kUnbounded);
  stream_transport(channel_write_fn write, close_fn close,
                   const char* protocol = "quic",
                   std::string peer_ip = std::string(),
                   unsigned int peer_port = 0,
                   std::size_t max_inflight = kUnbounded);
  ~stream_transport() override;

  const char* name() const override { return protocol_; }
  std::string peer_ip() const override { return peer_ip_; }
  unsigned int peer_port() const override { return peer_port_; }

  bool is_open() const override;
  bool send_text(const std::string& text) override;
  bool send_text(transport_channel channel, const std::string& text) override;
  bool send_binary(const uint8_t* data, std::size_t len) override;
  bool send_binary(transport_channel channel, const uint8_t* data,
                   std::size_t len) override;
  uint64_t take_video_drops() override;
  /// Bytes accepted by the bounded writer that the peer has not acknowledged
  /// yet, across every channel sharing the one window (the same figure the
  /// WebSocket writers report from their connection queue). Without it the
  /// host's stats panel and the tile cadence throttle saw zero backlog on
  /// QUIC direct sessions even while megabytes were queued. Unbounded writers
  /// keep no in-flight count and report zero.
  std::size_t video_backlog_bytes() const override;
  std::size_t control_backlog_bytes() const override {
    return control_backlog_bytes_;
  }
  void close(int code, const std::string& reason) override;
  void set_handlers(text_handler on_text, binary_handler on_binary,
                    close_handler on_close) override;

  /// Bytes accepted by write_ but not yet confirmed complete.
  std::size_t inflight_bytes() const {
    return inflight_.load(std::memory_order_relaxed);
  }

  /// One accepted write completed: `status` 0 when the peer confirmed all of
  /// its bytes, non-zero when the stream died before that. Bounded writers
  /// call this once per accepted write, in order. A non-zero status closes
  /// the transport, because the bytes can never arrive.
  void note_write(int status);

  /// Bytes received on the stream, in arrival order.
  void feed(const uint8_t* data, std::size_t len);
  /// The peer finished its side of the stream.
  void peer_closed(const std::string& reason);

 private:
  void deliver_close(int code, const std::string& reason);
  /// True when a write of @p len on @p channel fits under the budget.
  bool write_fits(transport_channel channel, std::size_t len) const;
  /// Hold one control packet for a later write. False (and the transport
  /// closed) when the backlog cap would be crossed.
  bool enqueue_control(const uint8_t* data, std::size_t len);
  /// Write held control packets in order until one no longer fits or the
  /// writer refuses, then stop.
  void flush_control_backlog();
  /// Budget check, hand-off to the writer, and in-flight accounting. Both
  /// send_text and send_binary use it, because the QUIC connection reports
  /// every accepted write, whatever channel produced it.
  bool accept_write(transport_channel channel, const uint8_t* data,
                    std::size_t len);

  const char* protocol_;
  std::string peer_ip_;
  unsigned int peer_port_ = 0;
  write_fn write_;
  channel_write_fn channel_write_;
  close_fn close_;
  /// Largest number of unconfirmed write bytes this transport holds; 0 means
  /// unbounded.
  std::size_t max_inflight_ = kUnbounded;
  /// Read from worker threads (port forward) and written on the loop.
  std::atomic<std::size_t> inflight_{0};
  /// Lengths of the accepted writes that are still waiting for note_write(),
  /// in the order they were accepted.
  std::deque<std::size_t> pending_writes_;
  /// Video frames a bounded writer refused locally (the direct TCP backlog).
  std::atomic<std::uint64_t> dropped_video_{0};
  /// Control packets waiting for the window, oldest first, and their total.
  std::deque<std::vector<uint8_t>> control_backlog_;
  std::size_t control_backlog_bytes_ = 0;
  /// Largest backlog held since the last drain, for the one-line report.
  std::size_t control_backlog_peak_ = 0;
  /// The "control traffic had to wait" line has been written.
  bool control_backlog_reported_ = false;
  text_handler text_;
  binary_handler binary_;
  close_handler on_close_;
  std::vector<uint8_t> buffer_;
  bool closed_ = false;
  bool close_delivered_ = false;
};

}  // namespace molink
