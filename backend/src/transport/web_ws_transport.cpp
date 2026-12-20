#include "transport/web_ws_transport.h"

#include <utility>

#include "transport/ws_send_window.h"
#include "protocol/frame_packet.h"

#ifndef MOLINK_HAVE_H2_WS
#define MOLINK_HAVE_H2_WS 0
#endif

#if MOLINK_HAVE_H2_WS
#include <webapp/uvcpp_web_ws.h>
#endif

namespace molink {

web_ws_transport::web_ws_transport(std::string protocol)
    : protocol_(std::move(protocol)) {}

web_ws_transport::~web_ws_transport() = default;

void web_ws_transport::set_peer(std::string ip, unsigned int port) {
  peer_ip_ = std::move(ip);
  peer_port_ = port;
}

bool web_ws_transport::is_open() const {
#if MOLINK_HAVE_H2_WS
  return !closed_ && session_ != nullptr && session_->is_open();
#else
  return false;
#endif
}

bool web_ws_transport::send_text(const std::string& text) {
  // Every text message on this session is a control message. Go through the
  // channel overload so the untyped path still gets the write window and
  // control accounting.
  return send_text(transport_channel::control, text);
}

bool web_ws_transport::send_binary(const uint8_t* data, std::size_t len) {
  // Classify by MOLK packet header so video, audio and file bytes reach the
  // channel whose share they belong to instead of entering the queue
  // unbounded.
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

bool web_ws_transport::send_binary(transport_channel channel,
                                   const uint8_t* data, std::size_t len) {
  if (!admit_channel(channel, len)) return false;
  return send_frame(false, data, len,
                    channel == transport_channel::control ? len : 0);
}

bool web_ws_transport::send_text(transport_channel channel,
                                 const std::string& text) {
  if (!admit_channel(channel, text.size())) return false;
  return send_frame(true, text.data(), text.size(),
                    channel == transport_channel::control ? text.size() : 0);
}

bool web_ws_transport::send_frame(bool text, const void* data,
                                  std::size_t len,
                                  std::size_t control_bytes) {
#if MOLINK_HAVE_H2_WS
  if (!is_open() || (data == nullptr && len > 0)) return false;
  const int rc =
      text ? session_->send_text(static_cast<const char*>(data), len)
           : session_->send_binary(data, len);
  if (rc != 0) return false;
  control_ledger_.record(ws_unmasked_frame_bytes(len), control_bytes);
  return true;
#else
  (void)text;
  (void)data;
  (void)len;
  (void)control_bytes;
  return false;
#endif
}

std::size_t web_ws_transport::video_backlog_bytes() const {
  return pending_bytes();
}

std::size_t web_ws_transport::control_backlog_bytes() const {
  return control_ledger_.control_backlog(pending_bytes());
}

uint64_t web_ws_transport::take_video_drops() {
  return dropped_video_.exchange(0, std::memory_order_relaxed);
}

std::size_t web_ws_transport::pending_bytes() const {
#if MOLINK_HAVE_H2_WS
  if (!is_open()) return 0;
  return connection_pending_send_bytes(*session_);
#else
  return 0;
#endif
}

bool web_ws_transport::admit_channel(transport_channel channel,
                                     std::size_t len) {
  switch (ws_write_admit(channel, len, pending_bytes())) {
    case ws_write_action::accept:
      return true;
    case ws_write_action::drop_video:
      dropped_video_.fetch_add(1, std::memory_order_relaxed);
      return false;
    case ws_write_action::refuse_file:
      return false;
    case ws_write_action::close_policy:
      close(transport_close::policy, "websocket send backlog exceeded");
      return false;
  }
  return false;
}

void web_ws_transport::close(int code, const std::string& reason) {
#if MOLINK_HAVE_H2_WS
  if (closed_) return;
  closed_ = true;
  control_ledger_.clear();
  if (session_ != nullptr) {
    uvcpp::uvcpp_web_ws_session* session = session_;
    session_ = nullptr;
    session->close(static_cast<uvcpp::ws_close_code>(code), reason);
  }
#else
  (void)code;
  (void)reason;
#endif
}

void web_ws_transport::set_handlers(text_handler on_text,
                                    binary_handler on_binary,
                                    close_handler on_close) {
  text_ = std::move(on_text);
  binary_ = std::move(on_binary);
  on_close_ = std::move(on_close);
}

#if MOLINK_HAVE_H2_WS
void web_ws_transport::attach(uvcpp::uvcpp_web_ws_session* session) {
  session_ = session;
  if (session == nullptr) return;
  std::weak_ptr<web_ws_transport> weak = weak_from_this();
  session->on_text([weak](const std::string& text) {
    if (auto self = weak.lock()) self->deliver_text(text);
  });
  session->on_binary([weak](const uint8_t* data, std::size_t len) {
    if (auto self = weak.lock()) self->deliver_binary(data, len);
  });
  session->on_close([weak](uvcpp::ws_close_code code,
                           const std::string& reason) {
    if (auto self = weak.lock()) {
      self->link_closed(static_cast<int>(code), reason);
    }
  });
  session->on_error([weak](int code, const std::string& reason) {
    if (auto self = weak.lock()) self->link_closed(code, reason);
  });
}

void web_ws_transport::deliver_text(const std::string& text) {
  if (!closed_ && text_) text_(text);
}

void web_ws_transport::deliver_binary(const uint8_t* data, std::size_t len) {
  if (!closed_ && binary_) binary_(data, len);
}

void web_ws_transport::link_closed(int code, const std::string& reason) {
  if (close_delivered_) return;
  close_delivered_ = true;
  closed_ = true;
  session_ = nullptr;
  control_ledger_.clear();
  if (on_close_) {
    close_handler handler = std::move(on_close_);
    on_close_ = nullptr;
    handler(code, reason);
  }
}
#endif

}  // namespace molink
