#include "transport/stream_transport.h"

#include <cstring>
#include <utility>
#include <vector>

#include "diag_log.h"
#include "protocol/frame_packet.h"

namespace molink {

stream_transport::stream_transport(write_fn write, close_fn close,
                                   const char* protocol, std::string peer_ip,
                                   unsigned int peer_port,
                                   std::size_t max_inflight)
    : protocol_(protocol != nullptr ? protocol : "stream"),
      peer_ip_(std::move(peer_ip)),
      peer_port_(peer_port),
      write_(std::move(write)),
      close_(std::move(close)),
      max_inflight_(max_inflight) {
  if (peer_ip_.empty()) peer_ip_ = protocol_;
}

stream_transport::stream_transport(channel_write_fn write, close_fn close,
                                   const char* protocol, std::string peer_ip,
                                   unsigned int peer_port,
                                   std::size_t max_inflight)
    : protocol_(protocol != nullptr ? protocol : "stream"),
      peer_ip_(std::move(peer_ip)),
      peer_port_(peer_port),
      channel_write_(std::move(write)),
      close_(std::move(close)),
      max_inflight_(max_inflight) {
  if (peer_ip_.empty()) peer_ip_ = protocol_;
}

stream_transport::~stream_transport() = default;

bool stream_transport::is_open() const {
  return !closed_ && (static_cast<bool>(write_) ||
                      static_cast<bool>(channel_write_));
}

bool stream_transport::send_text(const std::string& text) {
  return send_text(transport_channel::control, text);
}

bool stream_transport::send_text(transport_channel channel,
                                 const std::string& text) {
  if (!is_open()) return false;
  protocol::packet packet;
  packet.type = static_cast<uint8_t>(protocol::packet_type::control);
  packet.payload.assign(text.begin(), text.end());
  std::vector<uint8_t> bytes;
  std::string error;
  if (!protocol::encode_packet(packet, bytes, error)) return false;
  // The same accounting as binary sends: the QUIC connection reports every
  // accepted write back through note_write(), control packets included. The
  // channel is the caller's: port forwarding tags its forward-open/close text
  // as file so it shares the file lane's budget and order with forward_data.
  return accept_write(channel, bytes.data(), bytes.size());
}

bool stream_transport::accept_write(transport_channel channel,
                                    const uint8_t* data, std::size_t len) {
  if (channel == transport_channel::control) {
    // Reliable traffic waits for room instead of being refused. It also never
    // overtakes a packet already held: writing straight through while the
    // queue is non-empty would reorder the terminal stream.
    if (!control_backlog_.empty() || !write_fits(channel, len)) {
      return enqueue_control(data, len);
    }
  } else if (!control_backlog_.empty()) {
    // Everything else yields to the queue so it cannot be starved by a viewer
    // pulling files as fast as the window frees: files retry the same offset
    // and video is dropped.
    if (channel == transport_channel::video) {
      dropped_video_.fetch_add(1, std::memory_order_relaxed);
    }
    return false;
  }
  if (!write_fits(channel, len)) {
    if (channel == transport_channel::video) {
      dropped_video_.fetch_add(1, std::memory_order_relaxed);
    }
    return false;
  }
  const bool bounded = max_inflight_ != kUnbounded;
  if (bounded) {
    // Account before the hand-off: a writer is allowed to report completion
    // synchronously from inside write_stream(), and the pending entry has to
    // be there when that happens.
    pending_writes_.push_back(len);
    inflight_.fetch_add(len, std::memory_order_relaxed);
  }
  const bool accepted = channel_write_ ? channel_write_(channel, data, len)
                                       : write_(data, len);
  if (!accepted) {
    if (bounded && !pending_writes_.empty()) {
      // No completion will be reported for a write the writer refused.
      pending_writes_.pop_back();
      const std::size_t current = inflight_.load(std::memory_order_relaxed);
      inflight_.store(current > len ? current - len : 0,
                      std::memory_order_relaxed);
    }
    if (channel == transport_channel::video) {
      dropped_video_.fetch_add(1, std::memory_order_relaxed);
    }
    return false;
  }
  return true;
}

bool stream_transport::enqueue_control(const uint8_t* data, std::size_t len) {
  if (data == nullptr && len > 0) return false;
  if (control_backlog_bytes_ + len > kControlBacklogBytes) {
    // A bounded queue, so a peer that never drains cannot make the host grow
    // without limit. Dropping the bytes would leave a hole in the terminal
    // stream with no way to notice, so end the session with a reason instead.
    const std::string reason = "control backlog overflowed the send window";
    diag().log(diag_level::warn, "transport.backlog_overflow", reason,
               {{"peer", peer_ip_},
                {"queued", std::to_string(control_backlog_bytes_)},
                {"packet", std::to_string(len)}});
    control_backlog_.clear();
    control_backlog_bytes_ = 0;
    close(transport_close::policy, reason);
    deliver_close(transport_close::policy, reason);
    return false;
  }
  if (control_backlog_.empty()) {
    control_backlog_reported_ = false;
    control_backlog_peak_ = 0;
  }
  control_backlog_.emplace_back(data, data + len);
  control_backlog_bytes_ += len;
  if (control_backlog_bytes_ > control_backlog_peak_) {
    control_backlog_peak_ = control_backlog_bytes_;
  }
  return true;
}

void stream_transport::flush_control_backlog() {
  if (control_backlog_.empty()) return;
  if (!is_open()) {
    control_backlog_.clear();
    control_backlog_bytes_ = 0;
    return;
  }
  while (!control_backlog_.empty()) {
    if (!write_fits(transport_channel::control,
                    control_backlog_.front().size())) {
      return;
    }
    // Take the packet out before the hand-off: a writer is allowed to report
    // completion from inside the call, and the pending entry has to match the
    // one that completion pops.
    std::vector<uint8_t> packet = std::move(control_backlog_.front());
    control_backlog_.pop_front();
    control_backlog_bytes_ -= packet.size();
    pending_writes_.push_back(packet.size());
    inflight_.fetch_add(packet.size(), std::memory_order_relaxed);
    const bool accepted =
        channel_write_
            ? channel_write_(transport_channel::control, packet.data(),
                             packet.size())
            : write_(packet.data(), packet.size());
    if (!accepted) {
      // Nothing may overtake this packet, so it goes back to the head and the
      // next completion tries again.
      pending_writes_.pop_back();
      const std::size_t current = inflight_.load(std::memory_order_relaxed);
      inflight_.store(current > packet.size() ? current - packet.size() : 0,
                      std::memory_order_relaxed);
      control_backlog_bytes_ += packet.size();
      control_backlog_.push_front(std::move(packet));
      if (inflight_.load(std::memory_order_relaxed) == 0) {
        // Nothing is in flight, so no completion will ever free space and the
        // carrier refused a write it had room for: the stream is dead. Say so
        // instead of holding the bytes until the idle close.
        const std::string reason = "control write refused by the carrier";
        diag().log(diag_level::warn, "transport.backlog_stalled", reason,
                   {{"peer", peer_ip_},
                    {"queued", std::to_string(control_backlog_bytes_)}});
        close(transport_close::policy, reason);
        deliver_close(transport_close::policy, reason);
      }
      return;
    }
  }
  // The queue is empty again: one line saying control traffic had to wait,
  // with the high-water mark, so a slow link is visible in the log.
  if (!control_backlog_reported_ && control_backlog_peak_ > 0) {
    control_backlog_reported_ = true;
    diag().log(diag_level::info, "transport.backlog", "control traffic waited",
               {{"peer", peer_ip_},
                {"peak_bytes", std::to_string(control_backlog_peak_)}});
  }
}

bool stream_transport::send_binary(const uint8_t* data, std::size_t len) {
  // The untyped path still carries whole sessions: classify by packet header
  // so video keeps its channel through a bounded writer.
  transport_channel channel = transport_channel::control;
  switch (protocol::packet_stream_of(data, len)) {
    case protocol::packet_stream::video:
      channel = transport_channel::video;
      break;
    case protocol::packet_stream::audio:
      channel = transport_channel::audio;
      break;
    case protocol::packet_stream::file:
      channel = transport_channel::file;
      break;
    case protocol::packet_stream::control:
      break;
  }
  return send_binary(channel, data, len);
}

bool stream_transport::write_fits(transport_channel channel,
                                  std::size_t len) const {
  if (max_inflight_ == kUnbounded) return true;
  const std::size_t inflight = inflight_.load(std::memory_order_relaxed);
  if (len > max_inflight_) {
    // One packet larger than the whole window is accepted only when nothing
    // else is outstanding. A lossless keyframe can be tens of MiB, and a
    // clipboard image or a terminal burst can outgrow the window too;
    // refusing either would leave a hole that never fills, and queuing
    // anything behind it would keep the window pinned at zero.
    return (channel == transport_channel::video ||
            channel == transport_channel::control) &&
           inflight == 0;
  }
  // Bulk traffic cannot spend the whole window: the latency-sensitive channels
  // (control, audio) keep a reserve, and video leaves a share of the rest to
  // the file channel. Senders try video before file, so without that share
  // video refills every freed slot first and a file transfer crawls on the
  // leftovers until it looks stalled.
  std::size_t limit = max_inflight_;
  const bool latency_sensitive = channel == transport_channel::control ||
                                 channel == transport_channel::audio;
  if (!latency_sensitive) {
    limit = limit > kControlReserveBytes ? limit - kControlReserveBytes : 0;
    if (channel == transport_channel::video) {
      limit = limit > kFileShareBytes ? limit - kFileShareBytes : 0;
    }
  }
  if (len > limit) {
    // A single frame larger than its slice is still sent when nothing else
    // is outstanding (a lossless keyframe can be bigger than a slice); a
    // reliable message on the file channel never bypasses its limit.
    return channel == transport_channel::video && inflight == 0;
  }
  return inflight <= limit && len <= limit - inflight;
}

bool stream_transport::send_binary(transport_channel channel,
                                   const uint8_t* data, std::size_t len) {
  if (!is_open() || (data == nullptr && len > 0)) return false;
  return accept_write(channel, data, len);
}

void stream_transport::note_write(int status) {
  if (max_inflight_ == kUnbounded) return;
  if (!pending_writes_.empty()) {
    const std::size_t len = pending_writes_.front();
    pending_writes_.pop_front();
    const std::size_t current = inflight_.load(std::memory_order_relaxed);
    inflight_.store(current > len ? current - len : 0,
                    std::memory_order_relaxed);
  }
  if (status != 0) {
    // Those bytes will never arrive. Close the underlying stream (so the
    // peer is not left waiting on a half-open connection) and report once.
    if (close_) {
      close_fn fn = std::move(close_);
      close_ = nullptr;
      fn(transport_close::policy, "stream write failed before delivery");
    }
    deliver_close(transport_close::policy,
                  "stream write failed before delivery");
    return;
  }
  // Space just freed: reliable control traffic held behind the window goes
  // out now, in order.
  flush_control_backlog();
}

uint64_t stream_transport::take_video_drops() {
  return dropped_video_.exchange(0, std::memory_order_relaxed);
}

std::size_t stream_transport::video_backlog_bytes() const {
  return inflight_.load(std::memory_order_relaxed);
}

void stream_transport::close(int code, const std::string& reason) {
  if (closed_) return;
  closed_ = true;
  pending_writes_.clear();
  inflight_.store(0, std::memory_order_relaxed);
  control_backlog_.clear();
  control_backlog_bytes_ = 0;
  if (close_) {
    close_fn fn = std::move(close_);
    close_ = nullptr;
    fn(code, reason);
  }
}

void stream_transport::set_handlers(text_handler on_text, binary_handler on_binary,
                                  close_handler on_close) {
  text_ = std::move(on_text);
  binary_ = std::move(on_binary);
  on_close_ = std::move(on_close);
}

/// A byte-stream relay carries two kinds of bytes: MOLK packets, and the
/// carrier's own newline-terminated JSON notices (`relay-ready`,
/// `relay-closed`). A notice is shorter than a packet header, so it used to
/// sit at the head of the buffer until the idle close: the peer had left, but
/// the host kept the session, the capture and the session slot alive for
/// `idle_close_ms`. At a packet boundary the first byte is always either the
/// MOLK magic or the start of a notice, so a leading `{` is never payload.
constexpr std::size_t kMaxNoticeBytes = 256;

void stream_transport::feed(const uint8_t* data, std::size_t len) {
  if (closed_ || data == nullptr || len == 0) return;
  buffer_.insert(buffer_.end(), data, data + len);
  std::size_t consumed = 0;
  while (true) {
    const std::size_t available = buffer_.size() - consumed;
    if (available == 0) break;
    const uint8_t* packet = buffer_.data() + consumed;
    const std::size_t prefix = available < sizeof(protocol::kMagic)
                                   ? available
                                   : sizeof(protocol::kMagic);
    if (std::memcmp(packet, protocol::kMagic, prefix) != 0) {
      if (packet[0] == '{') {
        const void* newline = std::memchr(packet, '\n', available);
        if (newline == nullptr) {
          if (available > kMaxNoticeBytes) {
            deliver_close(transport_close::policy,
                          "relay notice without a newline");
            return;
          }
          break;  // the rest of the line has not arrived yet
        }
        const std::size_t line_len =
            static_cast<std::size_t>(static_cast<const uint8_t*>(newline) -
                                     packet);
        const std::string line(reinterpret_cast<const char*>(packet), line_len);
        consumed += line_len + 1;
        if (line.find("\"relay-closed\"") != std::string::npos) {
          if (consumed > 0) {
            buffer_.erase(buffer_.begin(), buffer_.begin() + consumed);
          }
          deliver_close(transport_close::normal, "relay peer left");
          return;
        }
        continue;  // an unrelated notice; it is not session data
      }
      deliver_close(transport_close::policy,
                    "bad packet magic on the byte stream");
      return;
    }
    if (available < protocol::kPacketHeaderSize) break;
    const uint32_t payload_len =
        static_cast<uint32_t>(packet[24]) |
        (static_cast<uint32_t>(packet[25]) << 8) |
        (static_cast<uint32_t>(packet[26]) << 16) |
        (static_cast<uint32_t>(packet[27]) << 24);
    if (payload_len > protocol::kMaxPayloadBytes) {
      deliver_close(transport_close::policy, "QUIC frame is too large");
      return;
    }
    const std::size_t total = protocol::kPacketHeaderSize + payload_len;
    if (buffer_.size() - consumed < total) break;
    const uint8_t type = packet[5];
    if (type == static_cast<uint8_t>(protocol::packet_type::control)) {
      if (text_) {
        text_(std::string(reinterpret_cast<const char*>(
                              packet + protocol::kPacketHeaderSize),
                          payload_len));
      }
    } else if (binary_) {
      binary_(packet, total);
    }
    consumed += total;
  }
  if (consumed > 0) {
    buffer_.erase(buffer_.begin(), buffer_.begin() + consumed);
  }
}

void stream_transport::peer_closed(const std::string& reason) {
  deliver_close(transport_close::normal, reason);
}

void stream_transport::deliver_close(int code, const std::string& reason) {
  if (close_delivered_) return;
  close_delivered_ = true;
  closed_ = true;
  // A closed stream holds nothing in flight, and a later note_write() from
  // the dead connection must not make it look busy.
  pending_writes_.clear();
  inflight_.store(0, std::memory_order_relaxed);
  control_backlog_.clear();
  control_backlog_bytes_ = 0;
  if (on_close_) {
    close_handler handler = std::move(on_close_);
    on_close_ = nullptr;
    handler(code, reason);
  }
}

}  // namespace molink
