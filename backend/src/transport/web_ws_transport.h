#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>

#include "transport/session_transport.h"
#include "transport/ws_control_ledger.h"

namespace uvcpp {
class uvcpp_web_ws_session;
}

namespace molink {

/// Adapts the webapp's transport-agnostic extended-CONNECT session (HTTP/2
/// RFC 8441 and HTTP/3 RFC 9220) to session_transport. The framework owns the
/// session; the transport borrows it and installs the inbound callbacks, so
/// the handler must keep this object alive until link_closed().
class web_ws_transport final
    : public session_transport,
      public std::enable_shared_from_this<web_ws_transport> {
 public:
  explicit web_ws_transport(std::string protocol);
  ~web_ws_transport() override;

  void set_peer(std::string ip, unsigned int port);

  const char* name() const override { return protocol_.c_str(); }
  const char* path() const override { return "direct"; }
  std::string peer_ip() const override { return peer_ip_; }
  unsigned int peer_port() const override { return peer_port_; }

  bool is_open() const override;
  bool send_text(const std::string& text) override;
  bool send_binary(const uint8_t* data, std::size_t len) override;
  /// Channel-aware send on the same websocket write window as the h1/h2/h3
  /// writers (video is refused and counted as a drop, a file chunk is refused
  /// so the pull loop retries it, control/audio may use the whole window).
  bool send_binary(transport_channel channel, const uint8_t* data,
                   std::size_t len) override;
  bool send_text(transport_channel channel, const std::string& text) override;
  std::size_t video_backlog_bytes() const override;
  std::size_t control_backlog_bytes() const override;
  uint64_t take_video_drops() override;
  void close(int code, const std::string& reason) override;
  void set_handlers(text_handler on_text, binary_handler on_binary,
                    close_handler on_close) override;

  /// Borrow a framework-owned session and install its callbacks.
  void attach(uvcpp::uvcpp_web_ws_session* session);
  /// Called from the session's inbound callbacks.
  void deliver_text(const std::string& text);
  void deliver_binary(const uint8_t* data, std::size_t len);
  void link_closed(int code, const std::string& reason);

 private:
  bool admit_channel(transport_channel channel, std::size_t len);
  bool send_frame(bool text, const void* data, std::size_t len,
                  std::size_t control_bytes);
  /// Bytes queued inside the framework session (in flight plus not yet
  /// written), read through a trait so older libuvcpp archives without the
  /// accessor compile to a zero backlog and keep their previous behaviour.
  std::size_t pending_bytes() const;

  std::string protocol_;
  std::string peer_ip_;
  unsigned int peer_port_ = 0;
  uvcpp::uvcpp_web_ws_session* session_ = nullptr;
  bool closed_ = false;
  bool close_delivered_ = false;
  std::atomic<std::uint64_t> dropped_video_{0};
  mutable ws_control_ledger control_ledger_;

  text_handler text_;
  binary_handler binary_;
  close_handler on_close_;
};

}  // namespace molink
