#include "surface/surface_compositor.h"
#include "transport/direct_proxy.h"

#include <nlohmann/json.hpp>

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <memory>
#include <map>
#include <mutex>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include <handle/uvcpp_loop.h>
#include <handle/uvcpp_timer.h>
#include <net/uvcpp_net_read.h>
#include <net/uvcpp_tcp_client.h>
#include <ssl/uvcpp_ssl_context.h>
#include <uvcpp/uvcpp_config.h>

#ifndef MOLINK_HAVE_H2_WS
#define MOLINK_HAVE_H2_WS 0
#endif

#if UVCPP_QUIC_ENABLE || MOLINK_HAVE_H2_WS
#include <handle/uvcpp_loop.h>
#endif
#if UVCPP_QUIC_ENABLE
#include <quic/uvcpp_quic_client.h>
#include <quic/uvcpp_quic_connection.h>
#endif
#if MOLINK_HAVE_H2_WS
#include <handle/uvcpp_timer.h>
#include <http2/uvcpp_h2_connection.h>
#include <http2/uvcpp_h2_ws_connection.h>
#endif

#include "capture/av1_frame.h"
#include "capture/pipeline_stats.h"
#include "diag_log.h"
#include "net/outbound_policy.h"
#include "surface/frame_surface.h"
#include "compression.h"
#include "protocol/frame_packet.h"
#include "transport/port_forward_bridge.h"
#include "transport/h2_ws_transport.h"
#include "transport/peer_transports.h"
#include "transport/relay_transport.h"
#include "transport/tcp_backlog_policy.h"
#include "transport/tls_pin.h"
#include "transport/stream_transport.h"
#include "util.h"

namespace molink {
namespace {

/// Serializes writes onto the TCP client (one async write at a time) with a
/// bounded backlog, matching the host's tcp_listener.
constexpr std::size_t kMaxTcpBacklogBytes = 8u * 1024u * 1024u;

/// How long one direct-transport rung may stay silent before the next one is
/// tried. The browser's own watchdog is far longer, and a silent QUIC
/// handshake used to leave the page blank until it fired.
constexpr uint64_t kLadderTimeoutMs = 3000;

/// File chunks the transport refused are held here and retried instead of
/// being dropped. The viewer's ack window keeps at most ~2 MiB in flight, so
/// this holds several windows' worth during a burst; beyond it the oldest
/// chunk is discarded and the viewer's 2 s ack timeout resends it.
constexpr std::size_t kMaxFileRetryBytes = 1024u * 1024u;

struct tcp_link_state {
  uvcpp::uvcpp_tcp_client* client = nullptr;
  std::shared_ptr<stream_transport> link;
  std::deque<std::string> queue;
  std::size_t queued = 0;
  bool writing = false;
  bool closed = false;
  /// One keyframe request a second while video is being dropped, so a stalled
  /// queue asks the host for a fresh baseline instead of only throwing frames
  /// away. The host applies its own one-per-second budget as well.
  std::chrono::steady_clock::time_point last_keyframe_request{};
};

void tcp_link_pump(const std::shared_ptr<tcp_link_state>& state);

/// Queues a `request-keyframe` control packet on the upstream link, but only
/// when the small message actually fits the backlog. The drop path calls this
/// after a video frame was refused; if there is no room yet the next drop will
/// try again once a write completed.
void tcp_request_keyframe(const std::shared_ptr<tcp_link_state>& state) {
  if (state->closed || state->client == nullptr) return;
  const auto now = std::chrono::steady_clock::now();
  if (state->last_keyframe_request.time_since_epoch().count() != 0 &&
      now - state->last_keyframe_request < std::chrono::seconds(1)) {
    return;
  }
  protocol::packet packet;
  packet.type = static_cast<uint8_t>(protocol::packet_type::control);
  const std::string text = "{\"type\":\"request-keyframe\"}";
  packet.payload.assign(text.begin(), text.end());
  std::vector<uint8_t> bytes;
  std::string error;
  if (!protocol::encode_packet(packet, bytes, error)) return;
  if (state->queued + bytes.size() > kMaxTcpBacklogBytes) return;
  state->last_keyframe_request = now;
  state->queue.emplace_back(reinterpret_cast<const char*>(bytes.data()),
                            bytes.size());
  state->queued += bytes.size();
  tcp_link_pump(state);
}

void tcp_link_fail(const std::shared_ptr<tcp_link_state>& state,
                   const std::string& reason) {
  if (state->closed) return;
  state->closed = true;
  state->queue.clear();
  state->queued = 0;
  uvcpp::uvcpp_tcp_client* client = state->client;
  state->client = nullptr;
  if (client != nullptr) {
    // Defer the session callback until the handle is closed: calling it from
    // inside a write completion would destroy the controller mid-call.
    client->close([state, reason] {
      if (state->link) state->link->peer_closed(reason);
    });
  }
}

void tcp_link_pump(const std::shared_ptr<tcp_link_state>& state) {
  if (state->writing || state->queue.empty() || state->closed) return;
  if (state->client == nullptr) {
    state->queue.clear();
    state->queued = 0;
    return;
  }
  auto chunk = std::make_shared<std::string>(std::move(state->queue.front()));
  state->queue.pop_front();
  const std::size_t size = chunk->size();
  state->writing = true;
  const int status = state->client->write(
      chunk->data(), chunk->size(), [state, chunk, size](int write_status) {
        state->writing = false;
        state->queued -= size;
        if (write_status != 0) {
          tcp_link_fail(state, "TCP write failed");
          return;
        }
        tcp_link_pump(state);
      });
  if (status != 0) {
    state->writing = false;
    state->queued -= size;
    tcp_link_fail(state, "TCP write failed");
  }
}

class direct_proxy final : public std::enable_shared_from_this<direct_proxy> {
 public:
  direct_proxy(uvcpp::uvcpp_ws_connection* browser, std::string host, int port,
               uvcpp::uvcpp_loop* loop,
               std::function<void(std::function<void()>)> post,
               std::shared_ptr<port_forward_manager> port_forward)
      : browser_(browser),
        host_(std::move(host)),
        port_(port),
        loop_(loop),
        post_(std::move(post)),
        forward_manager_(std::move(port_forward)) {}

  ~direct_proxy() { stop_worker(); }

  void start() {
    if (browser_ == nullptr) return;
    browser_->set_max_message_size(16u * 1024u * 1024u);
    std::shared_ptr<direct_proxy> self = shared_from_this();
    browser_->on_text([self](const std::string& text) {
      self->on_browser_text(text);
    });
    browser_->on_binary([self](const uint8_t* data, std::size_t len) {
      self->on_browser_binary(data, len);
    });
    browser_->on_close(
        [self](uvcpp::ws_close_code code, const std::string& reason) {
          self->on_browser_close(code, reason);
        });

    if (loop_ != nullptr) {
      auto timer = std::make_unique<uvcpp::uvcpp_timer>(loop_);
      if (timer->init() == 0) file_retry_timer_ = std::move(timer);
    }
    if (loop_ != nullptr) {
      auto timer = std::make_unique<uvcpp::uvcpp_timer>(loop_);
      if (timer->init() == 0) ladder_timer_ = std::move(timer);
    }
    start_worker();
    start_discovery();
  }

 private:
  /// The upstream leg has two shapes and the choice is made by the host:
  /// whisper to its `/api/transports` on a worker thread (the probe blocks),
  /// then either open one QUIC stream or keep the WebSocket fallback.
  void start_discovery() {
    if (post_ == nullptr) {
      start_ws_upstream();
      return;
    }
    const char* quic_setting = std::getenv("MOLINK_QUIC");
    if (quic_setting != nullptr &&
        (std::strcmp(quic_setting, "0") == 0 ||
         std::strcmp(quic_setting, "off") == 0)) {
      start_ws_upstream();
      return;
    }
#if !UVCPP_QUIC_ENABLE
    start_ws_upstream();
    return;
#else
    std::weak_ptr<direct_proxy> weak = weak_from_this();
    auto post = post_;
    // Detached on purpose: the probe can block for a few seconds, and the
    // browser may already be gone. It only touches copies and the weak_ptr,
    // and app.post drops the callback after shutdown.
    std::thread([weak, post, host = host_, port = port_] {
      const peer_transports info = probe_peer_transports(host, port);
      if (!info.reachable) {
        std::fprintf(stderr, "direct proxy: transport probe failed: %s\n",
                     info.error.c_str());
      }
      post([weak, info] {
        if (auto self = weak.lock()) self->on_peer_transports(info);
      });
    }).detach();
#endif
  }

  void on_peer_transports(const peer_transports& info) {
    if (closed_) return;
    http2_available_ = info.http2;
    // A port forward (docker/passt, FRP, NAT rewrite) shows this client a
    // different web port than the peer thinks it listens on, and the peer's
    // other listeners are advertised with the peer's own numbers. Dialling
    // those numbers from here reaches nothing (and a silent QUIC handshake
    // used to wedge the session for the full 60 s browser watchdog), so keep
    // to the port that already answered.
    const bool port_forwarded = info.web_port > 0 && info.web_port != port_;
    tcp_port_ = port_forwarded ? 0 : info.tcp_port;
    if (port_forwarded) {
      std::fprintf(stderr,
                   "direct proxy: peer advertises web port %d, reached on %d "
                   "(port forward); staying on this port\n",
                   info.web_port, port_);
    }
    if (!info.tls_cert.empty()) {
      pinned_certificate pin =
          pin_certificate(info.tls_cert, info.tls_fingerprint);
      if (pin.ok()) {
        pinned_ca_ = pin.ca_path;
        std::fprintf(stderr, "direct proxy: pinned peer certificate %s\n",
                     pin.fingerprint.c_str());
      } else {
        // A certificate that does not match its fingerprint is not a peer we
        // should pin; do not silently fall back to an unverified channel.
        std::fprintf(stderr, "direct proxy: %s; using the WebSocket fallback\n",
                     pin.error.c_str());
        start_ws_upstream();
        return;
      }
    }
#if UVCPP_QUIC_ENABLE
    if (!port_forwarded && info.quic_port > 0) {
      start_quic_upstream(info.quic_port);
      return;
    }
#endif
    if (!port_forwarded && info.tcp_port > 0) {
      start_tcp_upstream(info.tcp_port);
      return;
    }
    fallback_from_tcp();
  }

  /// The ladder: QUIC, then TCP, then HTTP/2 WebSocket, then the WebSocket
  /// baseline. h2c runs on the same web port the probe used.
  void fallback_from_quic() {
    if (tcp_port_ > 0) {
      start_tcp_upstream(tcp_port_);
      return;
    }
    fallback_from_tcp();
  }

  void fallback_from_tcp() {
#if MOLINK_HAVE_H2_WS
    if (http2_available_ && start_h2_upstream()) return;
#endif
    start_ws_upstream();
  }

  /// A QUIC/TCP rung that goes quiet must not hold the session: uvcpp's QUIC
  /// client can leave a handshake pending forever against a port that is
  /// dropped rather than refused, and the page then shows nothing until its
  /// own watchdog fires. One deadline covers whichever rung is in flight.
  void arm_ladder_timer(int stage) {
    ladder_stage_ = stage;
    ladder_waiting_ = true;
    if (ladder_timer_ == nullptr || closed_) return;
    if (transport_) {
      // The rung already attached (a synchronous callback); no deadline.
      ladder_waiting_ = false;
      return;
    }
    if (ladder_timer_->is_active()) ladder_timer_->stop();
    std::weak_ptr<direct_proxy> weak = weak_from_this();
    ladder_timer_->start(
        [weak](uvcpp::uvcpp_timer*) {
          if (auto self = weak.lock()) self->on_ladder_timeout();
        },
        kLadderTimeoutMs, 0);
  }

  void stop_ladder_timer() {
    if (ladder_timer_ && ladder_timer_->is_active()) ladder_timer_->stop();
  }

  void on_ladder_timeout() {
    if (closed_ || !ladder_waiting_) return;
    const int stage = ladder_stage_;
    ladder_waiting_ = false;
    ladder_stage_ = 0;
    if (stage == 1) {
      std::fprintf(stderr,
                   "direct proxy: QUIC handshake timed out; TCP next\n");
      if (quic_client_) {
        if (quic_client_->connection() != nullptr) {
          quic_client_->connection()->close();
        }
        quic_client_.reset();
      }
      fallback_from_quic();
      return;
    }
    std::fprintf(stderr,
                 "direct proxy: TCP connect timed out; using WebSocket\n");
    if (tcp_client_) {
      tcp_client_->close();
      tcp_client_.reset();
    }
    tcp_state_.reset();
    fallback_from_tcp();
  }

  void start_tcp_upstream(int tcp_port) {
    if (closed_ || transport_ || loop_ == nullptr) {
      start_ws_upstream();
      return;
    }
    tcp_state_ = std::make_shared<tcp_link_state>();
    tcp_client_ = std::make_unique<uvcpp::uvcpp_tcp_client>(loop_);
    tcp_state_->client = tcp_client_.get();
#if UVCPP_OPENSSL_ENABLE
    // The host's TCP data listener is TLS-only. Pin it to the certificate the
    // probe advertised; no advertised certificate means an older host, which
    // keeps the pre-pinning behaviour.
    tcp_tls_ = std::make_shared<uvcpp::uvcpp_ssl_context>(
        uvcpp::tls_mode::CLIENT);
    if (!pinned_ca_.empty() && tcp_tls_->load_ca_file(pinned_ca_)) {
      tcp_tls_->set_verify_mode(uvcpp::tls_verify_mode::PEER);
    } else {
      tcp_tls_->set_verify_mode(uvcpp::tls_verify_mode::NONE);
    }
    if (tcp_client_->enable_tls(tcp_tls_.get()) != 0) {
      std::fprintf(stderr, "direct proxy: TCP TLS setup failed\n");
      tcp_client_.reset();
      tcp_state_.reset();
      fallback_from_tcp();
      return;
    }
#else
    std::fprintf(stderr, "direct proxy: this build has no TLS\n");
    tcp_client_.reset();
    tcp_state_.reset();
    fallback_from_tcp();
    return;
#endif
    std::weak_ptr<direct_proxy> weak = weak_from_this();
    const int status = tcp_client_->connect(
        host_.c_str(), tcp_port, [weak, tcp_port](int connect_status) {
          if (auto self = weak.lock()) {
            self->on_tcp_connected(connect_status, tcp_port);
          }
        });
    if (status != 0) {
      std::fprintf(stderr, "direct proxy: TCP connect failed to start (%d)\n",
                   status);
      tcp_client_.reset();
      tcp_state_.reset();
      fallback_from_tcp();
      return;
    }
    arm_ladder_timer(2);
  }

  void on_tcp_connected(int status, int tcp_port) {
    if (closed_) return;
    ladder_waiting_ = false;
    stop_ladder_timer();
    if (status != 0 || !tcp_client_) {
      std::fprintf(stderr,
                   "direct proxy: TCP connect failed (%d); trying next\n",
                   status);
      tcp_client_.reset();
      tcp_state_.reset();
      fallback_from_tcp();
      return;
    }
    std::shared_ptr<tcp_link_state> state = tcp_state_;
    std::weak_ptr<direct_proxy> weak = weak_from_this();
    auto link = std::make_shared<stream_transport>(
        [state, weak](transport_channel channel, const uint8_t* data,
                      std::size_t len) {
          if (state->closed || state->client == nullptr) return false;
          switch (tcp_backlog_admit(channel, state->queued, len,
                                    kMaxTcpBacklogBytes)) {
            case tcp_backlog_action::accept:
              break;
            case tcp_backlog_action::drop_video:
              // The frame is obsolete by the time the backlog drains. Keep the
              // link and ask for a fresh baseline instead of tearing the
              // session down; control and file messages are still reliable.
              if (auto self = weak.lock()) self->note_video_drop();
              tcp_request_keyframe(state);
              return false;
            case tcp_backlog_action::fail_link:
              tcp_link_fail(state, "TCP send backlog exceeded");
              return false;
          }
          state->queue.emplace_back(reinterpret_cast<const char*>(data), len);
          state->queued += len;
          tcp_link_pump(state);
          return true;
        },
        [state](int, const std::string&) {
          if (state->closed) return;
          state->closed = true;
          state->queue.clear();
          state->queued = 0;
          uvcpp::uvcpp_tcp_client* active = state->client;
          state->client = nullptr;
          if (active != nullptr) active->close();
        },
        "tcp", host_, static_cast<unsigned int>(tcp_port));
    state->link = link;

    uvcpp::uvcpp_tcp_client* client = tcp_client_.get();
    client->set_on_close([state] {
      state->closed = true;
      state->client = nullptr;
      state->queue.clear();
      state->queued = 0;
      if (state->link) state->link->peer_closed("peer closed");
    });
    client->read_start_events(
        [state](uvcpp::uvcpp_tcp_client&, const uvcpp::net_read_result& r) {
          if (r.event != uvcpp::net_read_event::DATA) return;
          if (!state->closed && state->link) {
            state->link->feed(reinterpret_cast<const uint8_t*>(r.data), r.size);
          }
        });

    attach_transport(link);
    flush_pending();
  }

  void attach_transport(std::shared_ptr<session_transport> transport) {
    transport_ = std::move(transport);
    ladder_waiting_ = false;
    stop_ladder_timer();
    std::weak_ptr<direct_proxy> weak = weak_from_this();
    transport_->set_handlers(
        [weak](const std::string& text) {
          if (auto self = weak.lock()) {
            self->flush_pending();
            if (text.find("hello_required") != std::string::npos &&
                !self->hello_resent_ && !self->hello_text_.empty()) {
              self->transport_->send_text(self->hello_text_);
              self->hello_resent_ = true;
            }
            if (self->forward_bridge_ &&
                self->forward_bridge_->handle_text(text)) {
              return;
            }
            if (self->browser_ != nullptr) {
              self->browser_->send_text(text.data(), text.size());
            }
          }
        },
        [weak](const uint8_t* data, std::size_t len) {
          if (auto self = weak.lock()) {
            self->flush_pending();
            self->deliver_binary(data, len);
          }
        },
        [weak](int code, const std::string& reason) {
          if (auto self = weak.lock()) {
            self->closed_ = true;
            self->detach_forward();
            self->stop_worker();
            if (self->browser_ != nullptr) {
              self->browser_->close(static_cast<uvcpp::ws_close_code>(code),
                                    reason);
            }
            self->browser_ = nullptr;
          }
        });
    // This proxy only exists for an outbound session, i.e. this core is the
    // viewer. Attach the controller-side forward link as soon as the upstream
    // session is usable; listeners themselves predate the session.
    if (forward_manager_) {
      forward_bridge_ = std::make_unique<port_forward_bridge>(
          forward_manager_, transport_, post_);
      forward_bridge_->attach();
    }
  }

  void detach_forward() {
    if (forward_bridge_) {
      forward_bridge_->detach();
      forward_bridge_.reset();
    }
  }

#if MOLINK_HAVE_H2_WS
  /// HTTP/2 WebSocket (RFC 8441) on the host's web port. h2c prior knowledge
  /// is used because the direct web port is plain; the extended CONNECT is
  /// opened once the server's SETTINGS arrive.
  bool start_h2_upstream() {
    if (closed_ || transport_ || loop_ == nullptr || !http2_available_) {
      return false;
    }
    h2_client_ = std::make_unique<uvcpp::uvcpp_tcp_client>(loop_);
    h2_deadline_ =
        std::chrono::steady_clock::now() + std::chrono::seconds(3);
    std::weak_ptr<direct_proxy> weak = weak_from_this();
    const int status = h2_client_->connect(
        host_.c_str(), port_, [weak](int connect_status) {
          if (auto self = weak.lock()) self->on_h2_connected(connect_status);
        });
    if (status != 0) {
      std::fprintf(stderr,
                   "direct proxy: HTTP/2 connect failed to start (%d)\n",
                   status);
      stop_h2();
      return false;
    }
    return true;
  }

  void on_h2_connected(int status) {
    if (closed_ || transport_) {
      stop_h2();
      return;
    }
    if (status != 0 || !h2_client_) {
      std::fprintf(stderr,
                   "direct proxy: HTTP/2 TCP connect failed (%d); using WS\n",
                   status);
      stop_h2();
      start_ws_upstream();
      return;
    }
    h2_conn_ = std::make_unique<uvcpp::uvcpp_h2_connection>(
        h2_client_.get(), /*server_side=*/false);
    uvcpp::uvcpp_h2_session::callbacks h2_callbacks;
    uvcpp::uvcpp_h2_connection::callbacks connection_callbacks;
    std::weak_ptr<direct_proxy> weak = weak_from_this();
    connection_callbacks.on_disconnect = [weak](uvcpp::uvcpp_h2_connection&) {
      if (auto self = weak.lock()) self->on_h2_disconnected();
    };
    if (h2_conn_->start(h2_callbacks, connection_callbacks) != 0) {
      std::fprintf(stderr, "direct proxy: HTTP/2 session start failed\n");
      stop_h2();
      start_ws_upstream();
      return;
    }
    h2_timer_ = std::make_unique<uvcpp::uvcpp_timer>(loop_);
    if (h2_timer_->init() != 0) {
      std::fprintf(stderr, "direct proxy: HTTP/2 timer init failed\n");
      stop_h2();
      start_ws_upstream();
      return;
    }
    h2_timer_->start(
        [weak](uvcpp::uvcpp_timer*) {
          if (auto self = weak.lock()) self->try_h2_connect();
        },
        20, 20);
  }

  void try_h2_connect() {
    if (closed_ || transport_ || !h2_conn_) {
      stop_h2();
      return;
    }
    if (std::chrono::steady_clock::now() > h2_deadline_) {
      std::fprintf(stderr,
                   "direct proxy: HTTP/2 handshake timed out; using WS\n");
      stop_h2();
      start_ws_upstream();
      return;
    }
    const std::string authority = host_ + ":" + std::to_string(port_);
    auto link = std::make_shared<h2_ws_transport>(
        host_, static_cast<unsigned int>(port_));
    std::weak_ptr<h2_ws_transport> weak_link = link;
    uvcpp::uvcpp_h2_ws_connection::callbacks callbacks;
    callbacks.on_text = [weak_link](const std::string& text) {
      if (auto transport = weak_link.lock()) transport->deliver_text(text);
    };
    callbacks.on_binary = [weak_link](const uint8_t* data, std::size_t len) {
      if (auto transport = weak_link.lock()) {
        transport->deliver_binary(data, len);
      }
    };
    callbacks.on_close = [weak_link](uvcpp::ws_close_code code,
                                     const std::string& reason) {
      if (auto transport = weak_link.lock()) {
        transport->link_closed(static_cast<int>(code), reason);
      }
    };
    callbacks.on_error = [weak_link](int code, const std::string& reason) {
      if (auto transport = weak_link.lock()) {
        transport->link_closed(code, reason);
      }
    };
    auto ws = uvcpp::uvcpp_h2_ws_connection::connect(
        *h2_conn_, "/ws/session", authority, callbacks);
    if (ws == nullptr) return;  // SETTINGS not received yet; retry.
    if (h2_timer_) {
      h2_timer_->stop();
      h2_timer_.reset();
    }
    h2_ws_ = std::move(ws);
    h2_link_ = link;
    link->attach(h2_ws_.get());
    attach_transport(link);
    flush_pending();
  }

  void on_h2_disconnected() {
    if (closed_) return;
    if (!h2_client_ && !h2_conn_) return;
    if (h2_link_ && transport_ == h2_link_) {
      h2_link_->link_closed(transport_close::going_away,
                            "HTTP/2 connection closed");
      return;
    }
    if (!transport_) {
      stop_h2();
      start_ws_upstream();
    }
  }

  void stop_h2() {
    if (h2_timer_) {
      h2_timer_->stop();
      h2_timer_.reset();
    }
    h2_ws_.reset();
    h2_conn_.reset();
    std::unique_ptr<uvcpp::uvcpp_tcp_client> client = std::move(h2_client_);
    h2_client_.reset();
    if (client) client->close();
    h2_link_.reset();
  }
#endif

  void start_ws_upstream() {
    if (closed_ || transport_) return;
    auto relay = std::make_shared<relay_transport>(
        "ws://" + format_url_host(host_) + ":" + std::to_string(port_) +
            "/ws/session",
        std::string(), post_, /*relay_protocol=*/false);
    std::weak_ptr<direct_proxy> weak = weak_from_this();
    relay->set_ready_handler([weak] {
      if (auto self = weak.lock()) self->flush_pending();
    });
    attach_transport(relay);
    relay->start();
  }

#if UVCPP_QUIC_ENABLE
  void start_quic_upstream(int quic_port) {
    if (closed_ || transport_ || loop_ == nullptr) {
      start_ws_upstream();
      return;
    }
    // The discovery answer arrived over plain HTTP, so there is no
    // authenticated material to pin yet (the welcome's TLS fingerprint comes
    // only after a session exists). This leg is therefore encrypted but not
    // peer-verified, exactly like the plain `ws://` fallback it replaces; a
    // later device-ID integration can pin through the signaling exchange.
    quic_tls_ = std::make_shared<uvcpp::uvcpp_ssl_context>(
        uvcpp::tls_mode::CLIENT);
    if (!pinned_ca_.empty() && quic_tls_->load_ca_file(pinned_ca_)) {
      quic_tls_->set_verify_mode(uvcpp::tls_verify_mode::PEER);
    } else {
      // Older hosts do not publish a certificate; keep the encrypted but
      // unverified behaviour rather than refusing the session.
      quic_tls_->set_verify_mode(uvcpp::tls_verify_mode::NONE);
    }
    quic_tls_->set_alpn_protos({"molink"});
    quic_client_ = std::make_shared<uvcpp::uvcpp_quic_client>(loop_);
    quic_client_->set_ssl_context(quic_tls_.get());
    quic_client_->set_alpn_protos({"molink"});
    std::weak_ptr<direct_proxy> weak = weak_from_this();
    const int status = quic_client_->connect(
        host_.c_str(), quic_port,
        [weak](int connect_status) {
          if (auto self = weak.lock()) self->on_quic_connected(connect_status);
        });
    if (status != 0) {
      std::fprintf(stderr, "direct proxy: QUIC connect failed to start (%d)\n",
                   status);
      fallback_from_quic();
      return;
    }
    arm_ladder_timer(1);
  }

  void on_quic_connected(int status) {
    if (closed_) return;
    ladder_waiting_ = false;
    stop_ladder_timer();
    uvcpp::uvcpp_quic_connection* connection =
        quic_client_ ? quic_client_->connection() : nullptr;
    if (status != 0 || connection == nullptr) {
      std::fprintf(stderr,
                   "direct proxy: QUIC handshake failed (%d); TCP next\n",
                   status);
      fallback_from_quic();
      return;
    }
    const int64_t stream_id = connection->open_stream(true);
    if (stream_id < 0) {
      std::fprintf(stderr, "direct proxy: QUIC open_stream failed (%lld)\n",
                   static_cast<long long>(stream_id));
      connection->close();
      fallback_from_quic();
      return;
    }

    std::weak_ptr<direct_proxy> weak = weak_from_this();
    uvcpp::uvcpp_quic_connection::callbacks callbacks;
    callbacks.on_read = [weak, stream_id](
                            uvcpp::uvcpp_quic_connection&,
                            int64_t read_stream,
                            const uvcpp::net_read_result& result) {
      if (read_stream != stream_id) return;
      auto self = weak.lock();
      if (!self || !self->quic_link_) return;
      if (result.event == uvcpp::net_read_event::DATA) {
        self->quic_link_->feed(
            reinterpret_cast<const uint8_t*>(result.data), result.size);
      } else if (result.event == uvcpp::net_read_event::PEER_CLOSED) {
        self->quic_link_->peer_closed("host closed the QUIC stream");
      } else {
        self->quic_link_->peer_closed("QUIC stream read error");
      }
    };
    callbacks.on_close = [weak](uvcpp::uvcpp_quic_connection&, int code) {
      auto self = weak.lock();
      if (!self || !self->quic_link_) return;
      self->quic_link_->peer_closed("QUIC connection closed (" +
                                    std::to_string(code) + ")");
    };
    connection->set_callbacks(callbacks);

    auto link = std::make_shared<stream_transport>(
        [connection, stream_id](const uint8_t* data, std::size_t len) {
          return connection->write_stream(
                     stream_id, reinterpret_cast<const char*>(data), len,
                     false) == 0;
        },
        [connection](int, const std::string&) { connection->close(); });
    quic_link_ = link;
    attach_transport(link);
    flush_pending();
  }
#endif

  void on_browser_text(const std::string& text) {
    if (closed_) return;
    // The page cannot reach a console here; it tunnels decoder failures over
    // this channel so the core's log can carry the WebKit error text.
    if (text.find("\"client-log\"") != std::string::npos) {
      std::fprintf(stderr, "proxy: %s\n", text.c_str());
    }
    std::string outgoing = text;
    if (text.find("\"hello\"") != std::string::npos) {
      outgoing = inject_av1(text);
      hello_text_ = outgoing;
    } else if (text.find("\"quality\"") != std::string::npos) {
      note_quality(text);
    }
    if (!transport_ || !transport_->is_open()) {
      pending_text_.push_back(outgoing);
      return;
    }
    transport_->send_text(outgoing);
  }

  void on_browser_binary(const uint8_t* data, std::size_t len) {
    if (closed_ || data == nullptr) return;
    if (!transport_ || !transport_->is_open()) {
      pending_binary_.emplace_back(data, data + len);
      return;
    }
    send_upstream_binary(data, len);
  }

  /// Sends one browser packet upstream. A file chunk refused by the transport
  /// queue (the relay's file budget is 4 MiB) is retried, not dropped: a lost
  /// chunk used to surface as "file chunk is out of order". Video and audio
  /// keep their lossy behaviour.
  void send_upstream_binary(const uint8_t* data, std::size_t len) {
    if (!transport_ || !transport_->is_open()) {
      pending_binary_.emplace_back(data, data + len);
      return;
    }
    flush_file_retry();
    if (pending_file_.empty() && transport_->send_binary(data, len)) return;
    if (protocol::packet_stream_of(data, len) != protocol::packet_stream::file) {
      // Lossy channels: dropping is the existing backpressure policy.
      return;
    }
    while (!pending_file_.empty() &&
           pending_file_bytes_ + len > kMaxFileRetryBytes) {
      pending_file_bytes_ -= pending_file_.front().size();
      pending_file_.pop_front();
      std::fprintf(stderr,
                   "direct proxy: file retry queue full; a chunk waits for the "
                   "viewer's ack timeout\n");
    }
    if (pending_file_bytes_ + len > kMaxFileRetryBytes) return;
    pending_file_.emplace_back(data, data + len);
    pending_file_bytes_ += len;
    start_file_retry_timer();
  }

  void flush_file_retry() {
    if (!transport_ || !transport_->is_open()) return;
    while (!pending_file_.empty()) {
      const std::vector<uint8_t>& front = pending_file_.front();
      if (!transport_->send_binary(front.data(), front.size())) break;
      pending_file_bytes_ -= front.size();
      pending_file_.pop_front();
    }
    if (pending_file_.empty() && file_retry_timer_ &&
        file_retry_timer_->is_active()) {
      file_retry_timer_->stop();
    }
  }

  void start_file_retry_timer() {
    if (!file_retry_timer_ || file_retry_timer_->is_active()) return;
    std::weak_ptr<direct_proxy> weak = weak_from_this();
    file_retry_timer_->start(
        [weak](uvcpp::uvcpp_timer*) {
          if (auto self = weak.lock()) self->flush_file_retry();
        },
        5, 5);
  }

  void on_browser_close(uvcpp::ws_close_code code, const std::string& reason) {
    (void)code;
    (void)reason;
    browser_ = nullptr;
    closed_ = true;
    detach_forward();
    stop_worker();
    if (file_retry_timer_) file_retry_timer_->stop();
    stop_ladder_timer();
    ladder_waiting_ = false;
    pending_text_.clear();
    pending_binary_.clear();
    pending_file_.clear();
    pending_file_bytes_ = 0;
    if (transport_) transport_->close(transport_close::normal, "browser closed");
    transport_.reset();
#if UVCPP_QUIC_ENABLE
    // Also stop a QUIC handshake that has not delivered a transport yet.
    if (quic_client_ && quic_client_->connection() != nullptr) {
      quic_client_->connection()->close();
    }
#endif
#if MOLINK_HAVE_H2_WS
    stop_h2();
#endif
    if (tcp_client_) tcp_client_->close();
  }

  /// One video frame was dropped because the upstream TCP queue is full. The
  /// count feeds the pipeline's `dropped` summary; the log line is throttled
  /// so a sustained backlog writes one per two seconds, not one per frame.
  void note_video_drop() {
    video_pipeline().note_dropped(1);
    ++pending_video_drops_;
    const auto now = std::chrono::steady_clock::now();
    if (last_video_drop_log_.time_since_epoch().count() != 0 &&
        now - last_video_drop_log_ < std::chrono::seconds(2)) {
      return;
    }
    last_video_drop_log_ = now;
    const std::size_t frames = pending_video_drops_;
    pending_video_drops_ = 0;
    diag().log(diag_level::warn, "video.drop", std::string(),
               {{"reason", "backlog"}, {"frames", std::to_string(frames)}});
  }

  /// The page pushes the quality preset through this proxy; stream frames
  /// follow it (a sharp preset gets a sharper JPEG).
  void note_quality(const std::string& text) {
    try {
      const auto document = nlohmann::json::parse(text);
      if (!document.is_object()) return;
      if (document.value("type", std::string()) != "quality") return;
      const std::string mode = document.value("mode", std::string());
      if (mode == "smooth" || mode == "game") {
        stream_quality_ = 72;
      } else if (mode == "turbo") {
        stream_quality_ = 70;
      } else if (mode == "balanced") {
        stream_quality_ = 80;
      } else if (mode == "quality" || mode == "ultra" || mode == "lossless") {
        stream_quality_ = 88;
      }
    } catch (...) {
      // A malformed control message is not this proxy's business.
    }
  }

  void flush_pending() {
    if (flushed_ || !transport_ || !transport_->is_open()) return;
    flushed_ = true;
    for (const std::string& text : pending_text_) transport_->send_text(text);
    for (const std::vector<uint8_t>& data : pending_binary_) {
      send_upstream_binary(data.data(), data.size());
    }
    pending_text_.clear();
    pending_binary_.clear();
  }

  std::string inject_av1(const std::string& text) {
    // AV1 is decoded by the page (WebCodecs), so the host may only stream AV1
    // when the page says it can. The proxy no longer decodes AV1 itself and
    // has no fallback for a page without the codec: such a viewer simply is
    // not offered AV1 and the host picks H.264/VP9/tiles instead. Single-frame
    // AV1 (patches) is retired on the host, so `av1` is cleared either way.
    try {
      nlohmann::json hello = nlohmann::json::parse(text);
      if (!hello.is_object()) return text;
      bool native = false;
      const auto it = hello.find("av1_native");
      if (it != hello.end() && it->is_boolean()) native = it->get<bool>();
      // A native shell advertises decoders that the *local core* runs for the
      // shared surface. The page takes the same route through this proxy but
      // does its own decoding, so only clamp the native client.
      bool surface_client = false;
      const auto client = hello.find("client");
      if (client != hello.end() && client->is_string() &&
          client->get<std::string>() == "molink-native") {
        surface_client = true;
      }
      const auto surface = hello.find("surface");
      if (surface != hello.end() && surface->is_boolean() &&
          surface->get<bool>()) {
        surface_client = true;
      }
      hello.erase("av1");
      if (surface_client) {
#if !defined(MOLINK_HAVE_VPX) || !MOLINK_HAVE_VPX
        // This core has no libvpx: it cannot decode the host's VP9/VP8
        // stream, and claiming it left the native window blank while input
        // still worked. Tiles always decode (raw or zlib).
        hello["vp9_stream"] = false;
        hello["vp8_stream"] = false;
#endif
#if !defined(MOLINK_HAVE_DAV1D) || !MOLINK_HAVE_DAV1D
        hello["av1_native"] = false;
        hello.erase("av1_stream");
#else
        if (native) hello["av1_stream"] = true;
#endif
        // The core-side compositor has no H.264 decoder.
        hello["h264_stream"] = false;
      } else if (native) {
        hello["av1_stream"] = true;
      } else {
        hello.erase("av1_stream");
      }
      if (std::getenv("MOLINK_AV1_LOG") != nullptr &&
          hello.value("av1_stream", false)) {
        std::fprintf(stderr, "proxy: injected av1_stream into hello\n");
      }
      return hello.dump();
    } catch (...) {
      return text;
    }
  }


  // ---- AV1 transcoding (same contract as the device-ID proxy) ----------

  static bool packet_is_av1(const std::vector<uint8_t>& bytes) {
    return bytes.size() >=
               protocol::kPacketHeaderSize + protocol::kFrameHeaderSize &&
           std::memcmp(bytes.data(), protocol::kMagic,
                       sizeof(protocol::kMagic)) == 0 &&
           bytes[5] == static_cast<uint8_t>(protocol::packet_type::frame) &&
           (bytes[protocol::kPacketHeaderSize + 6] ==
                static_cast<uint8_t>(protocol::codec::av1) ||
            bytes[protocol::kPacketHeaderSize + 6] ==
                static_cast<uint8_t>(protocol::codec::av1_stream));
  }

  void start_worker() {
    if (worker_started_ || !post_ || !av1_decode_available()) return;
    worker_started_ = true;
    worker_ = std::thread([this] { worker_loop(); });
  }

  void stop_worker() {
    if (!worker_started_) return;
    {
      std::lock_guard<std::mutex> lock(queue_mutex_);
      stopping_ = true;
    }
    queue_cv_.notify_all();
    if (worker_.joinable()) worker_.join();
    worker_started_ = false;
    std::lock_guard<std::mutex> lock(queue_mutex_);
    binary_queue_.clear();
  }

  void deliver_binary(const uint8_t* data, std::size_t len) {
    if (closed_ || browser_ == nullptr || data == nullptr) return;
    if (forward_bridge_ && forward_bridge_->handle_binary(data, len)) return;
    // The native surface mirrors the picture the page receives (tile codecs
    // only for now; the streams wait for the core-side decoder).
    surface_ingest_packet(compositor_, data, len);
    // Every packet here crossed the network to the host, whether or not the
    // page will see its bytes: an AV1 patch is transcoded, so the page's own
    // byte counter would show the decoded (several times larger) size.
    note_frame_for_stats(data, len);
    wire_window_.fetch_add(len);
    // Forwarded on the loop thread: transcode() is a passthrough now, so the
    // worker only added a thread hop -- and its 8-packet queue dropped the
    // oldest packet under a burst. A dropped stream frame breaks the reference
    // chain and the picture smears until a keyframe.
    if (!worker_started_) {
      browser_->send_binary(reinterpret_cast<const char*>(data), len);
      return;
    }
    {
      std::lock_guard<std::mutex> lock(queue_mutex_);
      // A decoder slower than the link must not grow memory without bound;
      // drop the oldest packet, the next frame carries newer pixels.
      while (binary_queue_.size() >= 8) binary_queue_.pop_front();
      binary_queue_.emplace_back(data, data + len);
    }
    queue_cv_.notify_one();
  }

  /// Counts frames by codec and prints one line a second. This is what tells
  /// "the host's stream never reaches the proxy" apart from "the page receives
  /// it and does not paint it".
  void note_frame_for_stats(const uint8_t* data, std::size_t len) {
    if (len >= protocol::kPacketHeaderSize + protocol::kFrameHeaderSize &&
        data[5] == static_cast<uint8_t>(protocol::packet_type::frame)) {
      ++frame_codec_counts_[data[protocol::kPacketHeaderSize + 6]];
      ++frame_count_;
    }
    const auto now = std::chrono::steady_clock::now();
    if (last_frame_log_.time_since_epoch().count() != 0 &&
        now - last_frame_log_ < std::chrono::seconds(1)) {
      return;
    }
    last_frame_log_ = now;
    if (frame_count_ == 0) return;
    if (std::getenv("MOLINK_STREAM_LOG") == nullptr) {
      frame_codec_counts_.clear();
      frame_count_ = 0;
      return;
    }
    std::string line = "proxy: frames received";
    for (const auto& [codec, count] : frame_codec_counts_) {
      line += " codec" + std::to_string(codec) + "=" + std::to_string(count);
    }
    std::fprintf(stderr, "%s\n", line.c_str());
    frame_codec_counts_.clear();
    frame_count_ = 0;
  }

  /// One codec stat per second for the page's wire/decoded readout.
  void maybe_announce_codec(const uint8_t* data, std::size_t len) {
    if (closed_ || browser_ == nullptr) return;
    // Header-only check: copying a whole frame just to read six bytes was
    // pure overhead on the loop thread.
    if (len < protocol::kPacketHeaderSize + protocol::kFrameHeaderSize) return;
    if (std::memcmp(data, protocol::kMagic, sizeof(protocol::kMagic)) != 0) {
      return;
    }
    if (data[5] != static_cast<uint8_t>(protocol::packet_type::frame)) return;
    const uint8_t codec = data[protocol::kPacketHeaderSize + 6];
    if (codec != static_cast<uint8_t>(protocol::codec::av1) &&
        codec != static_cast<uint8_t>(protocol::codec::av1_stream)) {
      return;
    }
    const auto now = std::chrono::steady_clock::now();
    if (last_stat_.time_since_epoch().count() != 0 &&
        now - last_stat_ < std::chrono::seconds(1)) {
      return;
    }
    const double seconds =
        window_start_.time_since_epoch().count() == 0
            ? 0.0
            : std::chrono::duration<double>(now - window_start_).count();
    const std::size_t bytes = wire_window_.exchange(0);
    std::size_t wire_rate = 0;
    if (seconds > 0.2) wire_rate = static_cast<std::size_t>(bytes / seconds);
    window_start_ = now;
    last_stat_ = now;
    const bool full_frame =
        len > 6 && (data[6] & protocol::kPacketFlagTileRefresh) == 0;
    send_codec_stat(len, len, full_frame, wire_rate);
  }

  void worker_loop() {
    for (;;) {
      std::vector<uint8_t> packet;
      {
        std::unique_lock<std::mutex> lock(queue_mutex_);
        queue_cv_.wait(lock, [this] {
          return stopping_ || !binary_queue_.empty();
        });
        if (stopping_ && binary_queue_.empty()) return;
        packet = std::move(binary_queue_.front());
        binary_queue_.pop_front();
      }
      const bool av1 = packet_is_av1(packet);
      // A patch follows a tile frame (tile-refresh flag); an AV1-only picture
      // does not. The page uses this to label the stream as AV1 or AV1+tiles.
      const bool full_frame =
          av1 && (packet[6] & protocol::kPacketFlagTileRefresh) == 0;
      const std::size_t wire = packet.size();
      std::vector<uint8_t> out = transcode(std::move(packet));
      if (out.empty()) continue;
      const std::size_t decoded = out.size();
      bool announce = false;
      std::size_t wire_rate = 0;
      if (av1) {
        const auto now = std::chrono::steady_clock::now();
        if (last_stat_.time_since_epoch().count() == 0 ||
            now - last_stat_ >= std::chrono::seconds(1)) {
          const double seconds =
              window_start_.time_since_epoch().count() == 0
                  ? 0.0
                  : std::chrono::duration<double>(now - window_start_).count();
          const std::size_t bytes = wire_window_.exchange(0);
          if (seconds > 0.2) {
            wire_rate = static_cast<std::size_t>(
                static_cast<double>(bytes) / seconds);
          }
          window_start_ = now;
          last_stat_ = now;
          announce = true;
        }
      }
      std::weak_ptr<direct_proxy> weak = weak_from_this();
      std::vector<uint8_t> bytes = std::move(out);
      post_([weak, bytes = std::move(bytes), announce, wire, decoded,
             full_frame, wire_rate] {
        if (auto self = weak.lock()) {
          if (announce)
            self->send_codec_stat(wire, decoded, full_frame, wire_rate);
          self->send_to_browser(bytes.data(), bytes.size());
        }
      });
    }
  }

  void send_to_browser(const uint8_t* data, std::size_t len) {
    if (closed_ || browser_ == nullptr) return;
    browser_->send_binary(reinterpret_cast<const char*>(data), len);
  }

  void send_codec_stat(std::size_t wire, std::size_t decoded,
                       bool full_frame, std::size_t wire_rate) {
    if (closed_ || browser_ == nullptr) return;
    const std::string text = "{\"type\":\"codec\",\"av1\":true,\"wire\":" +
                             std::to_string(wire) + ",\"decoded\":" +
                             std::to_string(decoded) +
                             (full_frame ? ",\"full\":true" : "") +
                             ",\"wire_rate\":" + std::to_string(wire_rate) +
                             "}";
    browser_->send_text(text.data(), text.size());
  }

  std::vector<uint8_t> transcode(std::vector<uint8_t> bytes) {
    // AV1 is decoded by the page itself through WebCodecs; the proxy forwards
    // every packet unchanged. The old path decoded AV1 in the core and
    // re-encoded each picture as JPEG for the page, which capped the stream at
    // 20 fps and made AV1 feel slower than H.264. No decode, no JPEG, no
    // repaint throttle.
    return bytes;
  }

  uvcpp::uvcpp_ws_connection* browser_ = nullptr;
  std::string host_;
  int port_ = 0;
  uvcpp::uvcpp_loop* loop_ = nullptr;
  std::function<void(std::function<void()>)> post_;
  std::shared_ptr<session_transport> transport_;
  std::unique_ptr<port_forward_bridge> forward_bridge_;
  std::shared_ptr<port_forward_manager> forward_manager_;
  int tcp_port_ = 0;
  bool http2_available_ = false;
  std::string pinned_ca_;
  std::shared_ptr<uvcpp::uvcpp_ssl_context> tcp_tls_;
  std::unique_ptr<uvcpp::uvcpp_tcp_client> tcp_client_;
  std::shared_ptr<tcp_link_state> tcp_state_;
#if MOLINK_HAVE_H2_WS
  // Destruction order: the WS borrows the h2 connection, which borrows the
  // TCP client, so declare them in that order (reverse destruction).
  std::unique_ptr<uvcpp::uvcpp_tcp_client> h2_client_;
  std::unique_ptr<uvcpp::uvcpp_h2_connection> h2_conn_;
  std::unique_ptr<uvcpp::uvcpp_h2_ws_connection> h2_ws_;
  std::shared_ptr<h2_ws_transport> h2_link_;
  std::unique_ptr<uvcpp::uvcpp_timer> h2_timer_;
  std::chrono::steady_clock::time_point h2_deadline_{};
#endif
#if UVCPP_QUIC_ENABLE
  std::shared_ptr<uvcpp::uvcpp_ssl_context> quic_tls_;
  std::shared_ptr<uvcpp::uvcpp_quic_client> quic_client_;
  std::shared_ptr<stream_transport> quic_link_;
#endif
  std::deque<std::string> pending_text_;
  std::deque<std::vector<uint8_t>> pending_binary_;
  std::deque<std::vector<uint8_t>> pending_file_;
  std::size_t pending_file_bytes_ = 0;
  std::unique_ptr<uvcpp::uvcpp_timer> file_retry_timer_;
  /// Deadline for the direct-transport rung currently in flight.
  std::unique_ptr<uvcpp::uvcpp_timer> ladder_timer_;
  /// 1 = QUIC, 2 = TCP, 0 = nothing in flight.
  int ladder_stage_ = 0;
  bool ladder_waiting_ = false;
  std::string hello_text_;
  bool hello_resent_ = false;
  bool flushed_ = false;
  bool closed_ = false;

  std::thread worker_;
  std::mutex queue_mutex_;
  std::condition_variable queue_cv_;
  std::deque<std::vector<uint8_t>> binary_queue_;
  bool worker_started_ = false;
  bool stopping_ = false;
  std::chrono::steady_clock::time_point last_stat_{};
  /// The low-delay stream keeps reference frames, so one decoder lives for the
  /// whole session.
  av1_stream_decoder stream_decoder_;
  surface_compositor compositor_;
  /// JPEG quality for stream frames, following the viewer's preset.
  int stream_quality_ = 80;
  /// Last keyframe request for a broken stream (one a second).
  std::chrono::steady_clock::time_point last_stream_keyframe_request_{};
  /// Last time a stream frame was forwarded to the page (rate limit).
  std::chrono::steady_clock::time_point last_stream_forward_{};
  /// Host bytes received since the last codec stat (the true wire rate) and
  /// the start of that window. The window start is only touched by the worker.
  std::atomic<std::size_t> wire_window_{0};
  std::chrono::steady_clock::time_point window_start_{};
  /// Frame counts per codec since the last diagnostic line.
  std::map<uint8_t, int> frame_codec_counts_;
  int frame_count_ = 0;
  std::chrono::steady_clock::time_point last_frame_log_{};
  /// Egress drops on the bounded TCP link (see note_video_drop).
  std::size_t pending_video_drops_ = 0;
  std::chrono::steady_clock::time_point last_video_drop_log_{};
};

}  // namespace

uvcpp::uvcpp_web_ws_handler make_direct_handler(
    std::function<void(std::function<void()>)> post, uvcpp::uvcpp_loop* loop,
    std::function<bool()> host_only,
    std::shared_ptr<port_forward_manager> port_forward) {
  return [post = std::move(post), loop, host_only = std::move(host_only),
          port_forward = std::move(port_forward)](
             uvcpp::uvcpp_web_ws_request& request) {
    uvcpp::uvcpp_ws_connection* conn = request.connection();
    if (conn == nullptr) return;
    if (!is_loopback_peer(request.peer_ip())) {
      conn->close(uvcpp::ws_close_code::POLICY_VIOLATION,
                  "the direct proxy is local-only");
      return;
    }
    const std::string* host = request.query("host");
    const std::string* port = request.query("port");
    if (host == nullptr || host->empty() || port == nullptr) {
      conn->close(uvcpp::ws_close_code::POLICY_VIOLATION,
                  "host and port are required");
      return;
    }
    const int port_number = std::atoi(port->c_str());
    if (port_number <= 0 || port_number > 65535) {
      conn->close(uvcpp::ws_close_code::POLICY_VIOLATION,
                  "port must be 1..65535");
      return;
    }
    // Check the address this core is about to dial, never a caller-supplied
    // "source": only loopback survives host_only mode.
    if (gate_outbound_session(host_only ? host_only() : false, *host) ==
        outbound_verdict::host_only) {
      conn->close(uvcpp::ws_close_code::POLICY_VIOLATION,
                  kHostOnlyErrorCode);
      return;
    }
    auto proxy =
        std::make_shared<direct_proxy>(conn, *host, port_number, loop, post,
                                       port_forward);
    proxy->start();
  };
}

}  // namespace molink
