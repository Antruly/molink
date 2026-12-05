#include "transport/stream_transport.h"

#include <cstring>
#include <utility>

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
  if (!is_open()) return false;
  protocol::packet packet;
  packet.type = static_cast<uint8_t>(protocol::packet_type::control);
  packet.payload.assign(text.begin(), text.end());
  std::vector<uint8_t> bytes;
  std::string error;
  if (!protocol::encode_packet(packet, bytes, error)) return false;
  // The same accounting as binary sends: the QUIC connection reports every
  // accepted write back through note_write(), control packets included.
  return accept_write(transport_channel::control, bytes.data(), bytes.size());
}

bool stream_transport::accept_write(transport_channel channel,
                                    const uint8_t* data, std::size_t len) {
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
    // else is outstanding. A lossless keyframe can be tens of MiB; refusing
    // it would leave the picture frozen for good, and queuing anything behind
    // it would keep the window pinned at zero.
    return channel == transport_channel::video && inflight == 0;
  }
  return inflight <= max_inflight_ - len;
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
  }
}

uint64_t stream_transport::take_video_drops() {
  return dropped_video_.exchange(0, std::memory_order_relaxed);
}

void stream_transport::close(int code, const std::string& reason) {
  if (closed_) return;
  closed_ = true;
  pending_writes_.clear();
  inflight_.store(0, std::memory_order_relaxed);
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

void stream_transport::feed(const uint8_t* data, std::size_t len) {
  if (closed_ || data == nullptr || len == 0) return;
  buffer_.insert(buffer_.end(), data, data + len);
  std::size_t consumed = 0;
  while (buffer_.size() - consumed >= protocol::kPacketHeaderSize) {
    const uint8_t* packet = buffer_.data() + consumed;
    if (std::memcmp(packet, protocol::kMagic, sizeof(protocol::kMagic)) != 0) {
      deliver_close(transport_close::policy, "bad packet magic on the QUIC stream");
      return;
    }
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
  if (on_close_) {
    close_handler handler = std::move(on_close_);
    on_close_ = nullptr;
    handler(code, reason);
  }
}

}  // namespace molink
