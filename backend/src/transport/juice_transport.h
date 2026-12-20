#pragma once

#include <atomic>
#include <cstdint>
#include <map>
#include <memory>
#include <string>
#include <vector>

#include "p2p/ice_agent.h"
#include "transport/session_transport.h"

namespace molink {

/// Session transport over an ICE-selected UDP pair.
///
/// Each datagram carries one byte of framing followed by the payload:
///   0x00 + JSON text control message
///   0x01 + one MOLK binary packet
///
/// The browser side is bridged by the local core's /ws/connect proxy; the
/// remote core decodes the same framing in its session controller. ICE
/// datagrams are consumed by libjuice and never reach this layer.
class juice_transport final : public session_transport {
 public:
  juice_transport(std::shared_ptr<ice_agent> agent, std::string peer_ip,
                  unsigned int peer_port);
  ~juice_transport() override;

  const char* name() const override { return "udp"; }
  const char* path() const override { return "p2p"; }
  std::string peer_ip() const override { return peer_ip_; }
  unsigned int peer_port() const override { return peer_port_; }

  bool is_open() const override;
  bool send_text(const std::string& text) override;
  bool send_binary(const uint8_t* data, std::size_t len) override;
  /// Channel-aware send on the ICE socket's send window: video past its share
  /// is dropped (and counted), a file chunk is refused so the pull loop retries
  /// it, control/audio may use the whole window.
  bool send_text(transport_channel channel, const std::string& text) override;
  bool send_binary(transport_channel channel, const uint8_t* data,
                   std::size_t len) override;
  uint64_t take_video_drops() override;
  std::size_t video_backlog_bytes() const override;
  /// Control bytes handed to the ICE socket queue whose UDP write has not
  /// completed yet. `/api/stats` reads this to tell whether a control message
  /// is waiting behind saturated video/file datagrams.
  std::size_t control_backlog_bytes() const override;
  void close(int code, const std::string& reason) override;
  void set_handlers(text_handler on_text, binary_handler on_binary,
                    close_handler on_close) override;

  /// Called by the ICE agent for every non-ICE datagram.
  void handle_datagram(const uint8_t* data, std::size_t len);
  /// Called when the ICE agent fails or the selected pair is torn down.
  void notify_closed(int code, const std::string& reason);
  std::shared_ptr<ice_agent> agent() const { return agent_; }

 private:
  bool send_message(uint8_t kind, const uint8_t* data, std::size_t len,
                    bool count_control);
  bool admit_channel(transport_channel channel, std::size_t len);

  struct fragment_set {
    uint8_t kind = 0;
    uint16_t count = 0;
    std::size_t received_count = 0;
    std::vector<std::string> parts;
    std::vector<bool> received;
  };
  std::shared_ptr<ice_agent> agent_;
  std::string peer_ip_;
  unsigned int peer_port_ = 0;
  bool closed_ = false;
  uint64_t video_drops_ = 0;
  uint32_t next_message_id_ = 1;
  std::map<uint32_t, fragment_set> fragments_;

  /// Control bytes queued on the ICE socket and not yet handed to the kernel.
  /// Shared with the per-datagram completions, which may run after the
  /// transport has already reset it on close.
  std::shared_ptr<std::atomic<std::size_t>> control_backlog_ =
      std::make_shared<std::atomic<std::size_t>>(0);

  text_handler text_;
  binary_handler binary_;
  close_handler close_;
};

}  // namespace molink
