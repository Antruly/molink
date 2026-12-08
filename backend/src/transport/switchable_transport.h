#pragma once

#include <functional>
#include <memory>
#include <string>

#include "transport/session_transport.h"

namespace molink {

/// A session transport that starts on the relay and switches to the direct
/// ICE path once hole punching completes. File data stays on the reliable
/// relay. Everything that makes the picture decodable -- keyframes, tile
/// refreshes (which carry AV1 patches), the tile clock and the repair
/// requests that ask for them -- follows the video on ICE once the switch
/// happened: a relay
/// that goes half-open after the upgrade would swallow exactly those packets
/// while deltas keep arriving, leaving a permanently frozen picture.
class switchable_transport final
    : public session_transport,
      public std::enable_shared_from_this<switchable_transport> {
 public:
  explicit switchable_transport(std::shared_ptr<session_transport> initial);

  const char* name() const override;
  const char* path() const override;
  /// Control and file bytes stay on the relay even after the video moved to
  /// ICE, so the data-plane log has to report the relay, not the active path.
  const char* data_carrier() const override;
  const char* data_carrier_path() const override;
  std::string peer_ip() const override;
  unsigned int peer_port() const override;

  bool is_open() const override;
  transport_capabilities capabilities() const override;
  bool send_text(const std::string& text) override;
  bool send_text(transport_channel channel,
                 const std::string& text) override;
  bool send_binary(const uint8_t* data, std::size_t len) override;
  bool send_binary(transport_channel channel, const uint8_t* data,
                   std::size_t len) override;
  uint64_t take_video_drops() override;
  std::size_t video_backlog_bytes() const override;
  void close(int code, const std::string& reason) override;
  void set_handlers(text_handler on_text, binary_handler on_binary,
                    close_handler on_close) override;

  /// Install the completed ICE transport and switch to it. Safe to call
  /// after the relay is already in use; the relay is kept for the reliable
  /// subset above.
  void set_ice(std::shared_ptr<session_transport> ice);
  /// Called after the session moved to the ICE path (app loop).
  void set_switch_handler(std::function<void()> handler);

  bool switched() const { return switched_; }
  std::shared_ptr<session_transport> relay() const { return relay_; }
  std::shared_ptr<session_transport> ice() const { return ice_; }

 private:
  void wire(const std::shared_ptr<session_transport>& transport);
  /// True once the ICE transport replaced the relay as the active path.
  bool ice_active() const;
  /// Close every owned path and drop the references in the same call. The
  /// session closes exactly once, yet a closed transport object that stays
  /// referenced (a ladder timer, a QUIC client, a libjuice agent) keeps its
  /// socket and its relay pairing alive until the last owner lets go, which is
  /// why a reconnect right after a disconnect could still land on the old
  /// session. `notify` is the close handler to report with; it is cleared here
  /// first so closing a path cannot re-enter this transport.
  void release(int code, const std::string& reason, close_handler notify);

  std::shared_ptr<session_transport> active_;
  std::shared_ptr<session_transport> relay_;
  std::shared_ptr<session_transport> ice_;
  text_handler text_;
  binary_handler binary_;
  close_handler close_;
  bool switched_ = false;
  bool closed_ = false;
  std::function<void()> switch_handler_;
};

}  // namespace molink
