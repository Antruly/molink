#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <utility>

#include "transport/channel_scheduler.h"
#include "transport/relay_session.h"

namespace molink {

/// Session transport over the directory's /v1/relay WebSocket.
///
/// The relay pairs two devices of one signaling session and forwards whole
/// text/binary messages; there is no ICE and no fragmentation. The libuvcpp
/// WebSocket client owns its own loop, so it runs on a small thread: sends are
/// queued from the app loop, and inbound messages are posted back to it.
class relay_transport final : public relay_session {
 public:
  using post_fn = std::function<void(std::function<void()>)>;

  /// `relay_protocol` is false for a plain session WebSocket (`/ws/session`):
  /// the transport is ready as soon as the socket opens and the
  /// relay-ready/relay-closed texts are ordinary messages.
  relay_transport(std::string url, std::string ca_path, post_fn post,
                  bool relay_protocol = true,
                  std::string connect_id = std::string());
  ~relay_transport() override;

  /// The wire protocol to the relay endpoint, not the path: the relay will
  /// later be able to carry QUIC or another protocol without changing how the
  /// session is classified.
  const char* name() const override { return "websocket"; }
  const char* path() const override { return "relay"; }
  std::string peer_ip() const override { return "relay"; }
  unsigned int peer_port() const override { return 0; }

  bool is_open() const override;
  bool send_text(const std::string& text) override;
  bool send_text(transport_channel channel,
                 const std::string& text) override;
  bool send_binary(const uint8_t* data, std::size_t len) override;
  bool send_binary(transport_channel channel, const uint8_t* data,
                   std::size_t len) override;
  uint64_t take_video_drops() override;
  std::size_t video_backlog_bytes() const override;
  std::size_t control_backlog_bytes() const override;
  void close(int code, const std::string& reason) override;
  void set_handlers(text_handler on_text, binary_handler on_binary,
                    close_handler on_close) override;

  /// Called on the app loop once the server has paired both sides.
  void set_ready_handler(std::function<void()> ready);
  void set_progress_handler(std::function<void()> progress) override;
  void start();

 private:
  void thread_main();
  void notify_progress();
  void log_join_failed(const std::string& reason);
  /// @p chain_broken is set when the video budget policy discarded queued
  /// frames to make room; the caller must ask for a fresh baseline.
  bool enqueue(transport_channel channel, bool text, std::string data,
               bool keyframe = false, bool* chain_broken = nullptr);
  void deliver_close(int code, const std::string& reason);

  std::string url_;
  std::string ca_path_;
  std::string connect_id_;
  std::string endpoint_host_;
  int endpoint_port_ = 0;
  bool relay_protocol_ = true;
  post_fn post_;
  std::thread thread_;
  std::atomic<bool> running_{false};
  std::atomic<bool> ready_{false};
  std::atomic<bool> closed_{false};
  std::atomic<bool> stop_requested_{false};
  std::atomic<bool> close_delivered_{false};
  std::atomic<bool> join_acknowledged_{false};
  std::atomic<bool> join_failed_logged_{false};
  std::atomic<bool> progress_notified_{false};

  /// Count bytes awaiting write completion; relay_write_budget.h applies
  /// the shared window while reserving room for control and audio.

  mutable std::mutex send_mutex_;
  channel_scheduler sends_;
  std::atomic<std::size_t> inflight_bytes_{0};

  std::mutex handler_mutex_;
  text_handler text_;
  binary_handler binary_;
  close_handler close_;
  std::function<void()> ready_handler_;
  std::function<void()> progress_handler_;
};

}  // namespace molink
