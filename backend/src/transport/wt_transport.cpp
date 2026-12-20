#include "transport/wt_transport.h"

#include <cstring>
#include <type_traits>
#include <utility>

#include <http3/uvcpp_h3_connection.h>
#include <http3/uvcpp_h3_wt_session.h>

#include "protocol/frame_packet.h"
#include "transport/stream_transport.h"
#include "transport/ws_send_window.h"

namespace molink {

namespace {

/// Does the installed h3 connection expose the pending-bytes probe? The
/// probe covers h3 streams and -- with the raw-stream addition -- the
/// WebTransport streams written straight into QUIC. Older archives have no
/// accessor at all, so the reliable streams stay unbounded there, exactly as
/// before.
template <typename Connection, typename = void>
struct exposes_stream_pending_bytes : std::false_type {};
template <typename Connection>
struct exposes_stream_pending_bytes<
    Connection,
    std::void_t<decltype(std::declval<const Connection&>()
                             .stream_pending_bytes(int64_t{0}))>>
    : std::true_type {};

template <typename Connection>
std::size_t h3_stream_pending_bytes(const Connection* conn, int64_t sid) {
  if (conn == nullptr || sid < 0) return 0;
  if constexpr (exposes_stream_pending_bytes<Connection>::value) {
    return conn->stream_pending_bytes(sid);
  } else {
    return 0;
  }
}

}  // namespace

wt_transport::wt_transport(std::string peer) : peer_(std::move(peer)) {}

wt_transport::~wt_transport() = default;

void wt_transport::attach(uvcpp::uvcpp_h3_wt_session* session) {
  session_ = session;
}

void wt_transport::attach_connection(uvcpp::uvcpp_h3_connection* conn) {
  h3_ = conn;
}

void wt_transport::attach_peer_stream(uvcpp::uvcpp_h3_wt_stream* stream) {
  if (stream == nullptr) return;
  // The channel tag rides the first data callback, so this handler decides
  // the stream's role once and then keeps routing.
  auto first = std::make_shared<bool>(true);
  stream->on_data([this, stream, first](const uint8_t* data, std::size_t len) {
    if (*first && len > 0) {
      *first = false;
      if (data[0] == kFileStreamTag) {
        attach_file_stream(stream);
        if (len > 1) feed_file(data + 1, len - 1);
        return;
      }
      attach_control_stream(stream);
      feed_reliable(data, len);
      return;
    }
    if (stream == file_stream_) {
      feed_file(data, len);
    } else {
      feed_reliable(data, len);
    }
  });
}

void wt_transport::attach_control_stream(uvcpp::uvcpp_h3_wt_stream* stream) {
  if (reliable_ != nullptr || stream == nullptr) return;
  reliable_ = stream;
  reliable_->on_end([this] {
    link_closed(transport_close::normal, "webtransport stream ended");
  });
  stream_ = std::make_shared<stream_transport>(
      [this](const uint8_t* data, std::size_t len) {
        if (reliable_ == nullptr || !reliable_->is_open()) return false;
        return reliable_->write(data, len) == 0;
      },
      [this](int code, const std::string& reason) { deliver_close(code, reason); },
      "webtransport", peer_, 0);
  stream_->set_handlers(
      [this](const std::string& text) {
        if (text_) text_(text);
      },
      [this](const uint8_t* data, std::size_t len) {
        if (binary_) binary_(data, len);
      },
      [this](int code, const std::string& reason) {
        deliver_close(code, reason);
      });
}

void wt_transport::attach_file_stream(uvcpp::uvcpp_h3_wt_stream* stream) {
  if (file_stream_ != nullptr || stream == nullptr) return;
  file_stream_ = stream;
  // Its own framing instance: a file chunk must not interleave with control
  // bytes on the shared parser, and it has its own write path.
  file_transport_ = std::make_shared<stream_transport>(
      [this](const uint8_t* data, std::size_t len) {
        if (file_stream_ == nullptr || !file_stream_->is_open()) return false;
        return file_stream_->write(data, len) == 0;
      },
      [this](int, const std::string&) {},
      "webtransport", peer_, 0);
  file_transport_->set_handlers(
      [this](const std::string& text) {
        if (text_) text_(text);
      },
      [this](const uint8_t* data, std::size_t len) {
        if (binary_) binary_(data, len);
      },
      [this](int, const std::string&) {});
}

void wt_transport::feed_file(const uint8_t* data, std::size_t len) {
  if (file_transport_ != nullptr) file_transport_->feed(data, len);
}

void wt_transport::link_closed(int code, const std::string& reason) {
  if (closed_) return;
  closed_ = true;
  // The session owns its streams: once the session is gone this pointer is
  // dangling, so drop it before anything can ask is_open() again.
  reliable_ = nullptr;
  file_stream_ = nullptr;
  session_ = nullptr;
  h3_ = nullptr;
  deliver_close(code, reason);
}

std::string wt_transport::peer_ip() const { return peer_; }

bool wt_transport::is_open() const {
  return !closed_ && session_ != nullptr && reliable_ != nullptr &&
         reliable_->is_open();
}

std::size_t wt_transport::stream_pending(
    const uvcpp::uvcpp_h3_wt_stream* stream) const {
  if (stream == nullptr) return 0;
  return h3_stream_pending_bytes(h3_, stream->stream_id());
}

bool wt_transport::admit_reliable(transport_channel channel,
                                  const uvcpp::uvcpp_h3_wt_stream* stream,
                                  std::size_t len) {
  if (h3_ == nullptr || stream == nullptr) return true;
  if constexpr (!exposes_stream_pending_bytes<
                    uvcpp::uvcpp_h3_connection>::value) {
    return true;
  } else {
    const std::size_t pending = stream_pending(stream);
    switch (ws_write_admit(channel, len, pending)) {
      case ws_write_action::accept:
        return true;
      case ws_write_action::drop_video:
        ++video_drops_;
        return false;
      case ws_write_action::refuse_file:
        return false;
      case ws_write_action::close_policy:
        close(transport_close::policy, "webtransport send backlog exceeded");
        return false;
    }
    return false;
  }
}

std::size_t wt_transport::video_backlog_bytes() const {
  // Control and files ride two separate streams on the same QUIC connection,
  // each with its own write window. A file transfer can fill the file stream
  // while the control stream is empty, so reporting only the control stream
  // left the stats panel and the tile pressure check at zero while hundreds
  // of KiB of file data were still waiting. Both streams belong to the
  // viewer's backlog: sum them, like the single shared window everywhere else.
  return stream_pending(reliable_) + stream_pending(file_stream_);
}

std::size_t wt_transport::control_backlog_bytes() const {
  // Only the control stream: the file stream's pending bytes belong to the
  // file transfer and are reported through video_backlog_bytes() alone.
  return stream_pending(reliable_);
}

bool wt_transport::send_text(const std::string& text) {
  if (!admit_reliable(transport_channel::control, reliable_, text.size())) {
    return false;
  }
  return stream_ != nullptr && stream_->send_text(text);
}

bool wt_transport::send_text(transport_channel channel,
                             const std::string& text) {
  // Port forwarding tags forward-open/close as file so it stays ordered with
  // the file_data packets. Send it on the file stream when the peer opened
  // one, exactly like send_binary does for file packets.
  if (channel == transport_channel::file && file_transport_ != nullptr) {
    if (!admit_reliable(channel, file_stream_, text.size())) return false;
    return file_transport_->send_text(text);
  }
  if (channel != transport_channel::control &&
      channel != transport_channel::file) {
    return false;
  }
  if (!admit_reliable(channel, reliable_, text.size())) return false;
  return stream_ != nullptr && stream_->send_text(text);
}

bool wt_transport::send_binary(const uint8_t* data, std::size_t len) {
  // Classify the untyped binary path by the MOLK packet header so video,
  // audio and file bytes reach the stream/datagram share they belong to
  // instead of all queueing on the control stream.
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

bool wt_transport::send_binary(transport_channel channel, const uint8_t* data,
                               std::size_t len) {
  if (!is_open() || (data == nullptr && len > 0)) return false;
  // Audio and video both take the datagram path: they are latency-sensitive
  // and must not queue behind file bytes on the reliable stream.
  const bool datagram = channel == transport_channel::video ||
                        channel == transport_channel::audio;
  if (datagram && session_ != nullptr && len <= kDatagramFrameLimit) {
    const datagram_channel tag = channel == transport_channel::audio
                                     ? datagram_channel::audio
                                     : datagram_channel::video;
    const std::vector<datagram_fragment> fragments =
        fragment_frame(tag, data, len, next_frame_++);
    if (!fragments.empty()) {
      bool ok = true;
      for (const datagram_fragment& fragment : fragments) {
        if (session_->send_datagram(fragment.bytes.data(),
                                    fragment.bytes.size()) != 0) {
          ok = false;
          break;
        }
      }
      if (!ok && channel == transport_channel::video) {
        // One refused fragment loses the whole frame (the peer's reassembler
        // never completes it), so the host reports one dropped picture.
        ++video_drops_;
      }
      // A datagram the stack refused (no datagram support, or a queue that is
      // full) is not worth turning into a reliable send: the frame is already
      // late, and the repair loop covers the loss.
      return ok;
    }
  }
  // Files get their own stream when the peer opened one: a transfer cannot
  // then sit in front of control messages.
  if (channel == transport_channel::file && file_transport_ != nullptr) {
    if (!admit_reliable(channel, file_stream_, len)) return false;
    return file_transport_->send_binary(data, len);
  }
  // Everything else -- control, and any frame too large to fragment -- rides
  // the control stream.
  if (!admit_reliable(channel, reliable_, len)) return false;
  return stream_ != nullptr && stream_->send_binary(data, len);
}

uint64_t wt_transport::take_video_drops() {
  uint64_t drops = video_drops_;
  video_drops_ = 0;
  // Frames too large for datagrams ride the reliable stream; a bounded
  // writer there can refuse them too.
  if (stream_) drops += stream_->take_video_drops();
  if (file_transport_) drops += file_transport_->take_video_drops();
  return drops;
}

void wt_transport::close(int code, const std::string& reason) {
  if (closed_) return;
  closed_ = true;
  if (session_ != nullptr) session_->close(0, reason);
  reliable_ = nullptr;
  file_stream_ = nullptr;
  session_ = nullptr;
  h3_ = nullptr;
  deliver_close(code, reason);
}

void wt_transport::set_handlers(text_handler on_text, binary_handler on_binary,
                                close_handler on_close) {
  text_ = std::move(on_text);
  binary_ = std::move(on_binary);
  close_ = std::move(on_close);
}

void wt_transport::feed_reliable(const uint8_t* data, std::size_t len) {
  if (stream_ != nullptr) stream_->feed(data, len);
}

void wt_transport::feed_datagram(const uint8_t* data, std::size_t len) {
  const datagram_channel tag = datagram_channel_of(data, len);
  datagram_reassembler& assembler = tag == datagram_channel::audio
                                        ? audio_reassembly_
                                        : video_reassembly_;
  std::vector<uint8_t> frame;
  if (!assembler.push(data, len, frame)) return;
  if (frame.empty()) return;
  ++frames_received_;
  if (binary_) binary_(frame.data(), frame.size());
}

void wt_transport::deliver_close(int code, const std::string& reason) {
  if (close_delivered_) return;
  close_delivered_ = true;
  closed_ = true;
  if (close_) {
    close_handler handler = std::move(close_);
    close_ = nullptr;
    handler(code, reason);
  }
}

}  // namespace molink
