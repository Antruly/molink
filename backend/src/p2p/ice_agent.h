#pragma once

#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include <handle/uvcpp_loop.h>
#include <handle/uvcpp_timer.h>
#include <handle/uvcpp_udp.h>
#include <juice/juice.h>

#include "p2p/ice_grace.h"

namespace molink {

/// Which local addresses an ICE agent offers to the peer.
///
/// `any` is what the host uses: one dual-stack socket gathers the LAN IPv4
/// address and every dialable IPv6 address on the same port, and the peer
/// picks whichever it can reach. The two single-family values exist so a
/// caller can force a path — the acceptance test uses them to prove the IPv6
/// pair works on its own, and a host behind a broken IPv6 setup can pin v4
/// instead of waiting for a v6 pair to time out.
enum class ice_family { any, ipv4, ipv6 };

/// One ICE agent with an application-owned UDP socket.
///
/// The socket is a libuvcpp `uvcpp_udp` bound to an ephemeral IPv4 port, so it
/// runs on the same libuv instance as the rest of the core. libjuice runs in
/// external-socket mode: no socket or thread of its own. Inbound datagrams are
/// fed to `juice_agent_input()`, outbound ICE packets go through `try_send`,
/// and a `uvcpp_timer` drives `juice_agent_tick()`. Application datagrams are
/// handed to the data callback unchanged.
///
/// Threading: every method and callback runs on the libuvcpp loop.
class ice_agent {
 public:
  using candidate_handler = std::function<void(const std::string& sdp)>;
  using gathering_handler = std::function<void()>;
  using state_handler = std::function<void(int state)>;
  using data_handler = std::function<void(const uint8_t* data, std::size_t len)>;

  explicit ice_agent(uvcpp::uvcpp_loop* loop);
  ~ice_agent();

  ice_agent(const ice_agent&) = delete;
  ice_agent& operator=(const ice_agent&) = delete;

  /// Bind the socket and start gathering. `stun_host` may be empty (host
  /// candidates only). @p family defaults to `any`: a single dual-stack socket
  /// whose candidates cover IPv4 and IPv6 on the same port.
  bool start(const std::string& stun_host, uint16_t stun_port,
             std::string& error, ice_family family = ice_family::any);
  void set_handlers(candidate_handler candidate, gathering_handler gathering,
                    state_handler state, data_handler data);
  void set_data_handler(data_handler data);
  // Runs on the app loop after libjuice returns, so it may close the agent.
  void set_session_state_handler(state_handler state) {
    session_state_ = std::move(state);
  }

  bool apply_remote_offer(const std::string& sdp,
                          const std::vector<std::string>& candidates);
  void add_remote_candidate(const std::string& sdp);
  void remote_gathering_done();

  std::string local_description() const;
  int state() const;
  /// Send one application datagram. @p on_complete (optional) runs exactly
  /// once: after the loop has handed the datagram to the kernel, or right
  /// away when the datagram could not be queued. Callers use it to count
  /// bytes still waiting in the socket queue per channel.
  bool send(const uint8_t* data, std::size_t len,
            std::function<void()> on_complete = {});
  /// Bytes of outbound datagrams still queued in the socket (the loop has not
  /// drained them yet). Used by the ICE session transport to bound its send
  /// window per channel instead of letting video grow the queue without limit.
  std::size_t pending_send_bytes();
  /// Remote endpoint of the selected pair, "ip:port"; empty until connected.
  std::string selected_remote() const;

  void close();

 private:
  static int sendto_callback(void* user_ptr, const void* data, std::size_t size,
                             const void* dst, int dstlen);
  static void on_state(juice_agent_t* agent, juice_state_t state,
                       void* user_ptr);
  static void on_candidate(juice_agent_t* agent, const char* sdp,
                           void* user_ptr);
  static void on_gathering_done(juice_agent_t* agent, void* user_ptr);
  void receive_datagram(const uint8_t* data, std::size_t len,
                        const struct sockaddr* src);
  void tick();
  void deliver_data(const uint8_t* data, std::size_t len);

  uvcpp::uvcpp_loop* loop_ = nullptr;
  juice_agent_t* agent_ = nullptr;
  std::unique_ptr<uvcpp::uvcpp_udp> udp_;
  std::unique_ptr<uvcpp::uvcpp_timer> timer_;
  /// Fixed local UDP port from MOLINK_P2P_PORT (0 = ephemeral). A predictable
  /// port lets a firewall rule admit the peer's connectivity checks.
  uint16_t bind_port_ = 0;
  /// The bound socket is AF_INET6 with IPV6_V6ONLY=0, so every IPv4
  /// destination must be sent as its IPv4-mapped form.
  bool ipv6_socket_ = false;
  bool started_ = false;
  bool closed_ = false;
  /// DISCONNECTED is recoverable; only a grace-period expiry closes the
  /// session. FAILED still closes immediately.
  ice_disconnect_grace grace_;

  candidate_handler candidate_;
  gathering_handler gathering_;
  state_handler state_;
  state_handler session_state_;
  data_handler data_;
  /// Completion of the application datagram being handed to libjuice right
  /// now. juice_send calls the send callback synchronously, so the callback
  /// moves it into the queued UDP send; it is empty between sends.
  std::function<void()> send_complete_;
};

}  // namespace molink
