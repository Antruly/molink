#pragma once

#include <cstddef>
#include <functional>
#include <memory>
#include <string>
#include <vector>

#include "transport/relay_session.h"

namespace uvcpp {
class uvcpp_loop;
class uvcpp_timer;
}

namespace molink {

/// Tries a relay endpoint at a time, in preference order, until one pairs.
///
/// The directory lists quic, tcp and websocket endpoints; a firewall or a
/// stopped listener can make the preferred one fail before `relay-ready`.
/// Each attempt gets a deadline, and a failure (or timeout) moves to the next
/// endpoint while the session is still unauthenticated. Once a transport is
/// ready it becomes the active one and later failures are reported normally
/// (ICE may still be delivering the session in parallel).
///
/// Threading: app loop only, like the transports it wraps.
class relay_ladder final : public relay_session {
 public:
  /// How long a relay attempt that has reached the endpoint (`relay: join
  /// acknowledged`) keeps waiting for the peer to attach and pair.
  static constexpr int kJoinWaitTimeoutMs = 45000;

  using factory = std::function<std::shared_ptr<relay_session>()>;
  /// Receives one structured line per attempt (`relay attempt
  /// protocol=... result=... reason=...`) and one when the ladder runs out.
  /// Defaults to stderr, which the field probes read; tests inject a
  /// buffer instead.
  using log_sink = std::function<void(const std::string&)>;

  /// `loop` drives the per-attempt timer; nullptr disables it (tests).
  relay_ladder(uvcpp::uvcpp_loop* loop, std::vector<factory> factories,
               int attempt_timeout_ms = 6000, log_sink log = nullptr);
  ~relay_ladder() override;

  const char* name() const override { return active_protocol_.c_str(); }
  const char* path() const override { return "relay"; }
  std::string peer_ip() const override { return "relay"; }
  unsigned int peer_port() const override { return 0; }

  bool is_open() const override;
  bool send_text(const std::string& text) override;
  bool send_text(transport_channel channel, const std::string& text) override;
  bool send_binary(const uint8_t* data, std::size_t len) override;
  bool send_binary(transport_channel channel, const uint8_t* data,
                   std::size_t len) override;
  uint64_t take_video_drops() override;
  std::size_t video_backlog_bytes() const override;
  std::size_t control_backlog_bytes() const override;
  void close(int code, const std::string& reason) override;
  void set_handlers(text_handler on_text, binary_handler on_binary,
                    close_handler on_close) override;
  void set_ready_handler(std::function<void()> ready) override;
  void set_progress_handler(std::function<void()> progress) override;
  void start() override;

 private:
  void try_next();
  void install_handlers();
  void on_active_ready();
  void on_active_progress();
  void on_active_closed(int code, const std::string& reason);
  void start_timer(int timeout_ms = 0);
  void stop_timer();
  void deliver_close(int code, const std::string& reason);
  /// Parks an abandoned transport until the next loop tick.
  void retire(std::shared_ptr<relay_session> transport);
  /// Emits one `relay attempt ...` line and remembers the outcome.
  void log_attempt(const std::string& protocol, bool ok,
                   const std::string& reason);

  uvcpp::uvcpp_loop* loop_;
  std::vector<factory> factories_;
  std::size_t next_ = 0;
  int attempt_timeout_ms_;
  log_sink log_;
  /// Structured relay-path evidence, counted independently of `next_` so a
  /// factory that declines to build a transport still shows up in the line.
  std::size_t attempts_ = 0;
  std::string active_protocol_ = "relay";
  /// Protocol of the attempt currently in flight; the active transport's own
  /// `name()` is used for the ready line when there is one.
  std::string attempt_protocol_ = "relay";
  std::shared_ptr<relay_session> active_;
  /// An abandoned transport is usually reported dead **from inside its own data
  /// callback** (a `relay-error` text frame). Dropping the last reference there
  /// frees it -- and its WebSocket parser -- while that parser is still on the
  /// stack; the next frame in the same read then runs on freed memory
  /// (`trampoline_frame` with a null argument, 2026-10-29). Park it here and
  /// release it on the next tick, outside every callback.
  std::vector<std::shared_ptr<relay_session>> retired_;
  std::unique_ptr<uvcpp::uvcpp_timer> timer_;
  /// Declared after `retired_` so it is destroyed before it: a pending retire
  /// can never outlive the vector it clears.
  std::unique_ptr<uvcpp::uvcpp_timer> retire_timer_;

  bool started_ = false;
  bool ready_ = false;
  bool closed_ = false;
  bool close_delivered_ = false;
  /// The attempt in flight already reported a `result=fail` line.
  bool attempt_logged_fail_ = false;
  /// The attempt in flight reached the relay (`relay: join acknowledged`).
  /// From then on the pairing is bidirectional and must be allowed to wait
  /// for the peer instead of detaching on the short per-endpoint deadline.
  bool attempt_acknowledged_ = false;
  /// The destructor is running: park transports, never arm the retire timer.
  bool destroying_ = false;

  text_handler text_;
  binary_handler binary_;
  close_handler on_close_;
  std::function<void()> ready_handler_;
  std::function<void()> progress_handler_;
};

}  // namespace molink
