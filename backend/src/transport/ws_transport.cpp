#include "transport/ws_transport.h"

#include <cstddef>
#include <functional>
#include <type_traits>
#include <utility>

#include "diag_log.h"
#include "platform/socket.h"
#include "protocol/frame_packet.h"
#include "transport/ws_send_window.h"
#include "util.h"

namespace molink {
namespace {

/// Does this libuvcpp release let us reach the TCP socket under the websocket
/// connection? The same 1.9 line has no get_tcp_client(); there the kernel's
/// send queue stays untracked, as it was before.
template <typename Connection, typename = void>
struct exposes_socket_fileno : std::false_type {};
template <typename Connection>
struct exposes_socket_fileno<
    Connection,
    std::void_t<
        decltype(std::declval<Connection&>().get_tcp_client()),
        decltype(std::declval<Connection&>().get_tcp_client()->get_tcp()),
        decltype(std::declval<Connection&>()
                     .get_tcp_client()
                     ->get_tcp()
                     ->fileno(std::declval<uv_os_sock_t&>()))>>
    : std::true_type {};

/// Bytes already handed to the kernel that the peer has not confirmed yet.
/// A websocket write completes as soon as the kernel accepts the bytes, so on
/// a slow link megabytes of video can sit in the socket send buffer while the
/// library's own queue is empty. The write window has to see them or it does
/// not bound the delay a viewer (and a file chunk behind the video) pays.
template <typename Connection>
std::size_t connection_kernel_queue_bytes(Connection& conn) {
  if constexpr (exposes_socket_fileno<Connection>::value) {
    uvcpp::uvcpp_tcp_client* client = conn.get_tcp_client();
    if (client == nullptr) return 0;
    uvcpp::uvcpp_tcp* tcp = client->get_tcp();
    if (tcp == nullptr) return 0;
    uv_os_sock_t sock = 0;
    if (tcp->fileno(sock) != 0) return 0;
    return platform::socket_send_queue_bytes(
        static_cast<platform::socket_handle>(sock));
  }
  return 0;
}

constexpr std::uint64_t kSendFailedLogIntervalMs = 1000;

/// Does this libuvcpp release let a send carry a completion callback? Older
/// archives only have the two-argument form; there the control backlog stays
/// unreported (0), the same way an older archive reports no pending bytes.
template <typename Connection, typename = void>
struct accepts_send_callback : std::false_type {};
template <typename Connection>
struct accepts_send_callback<
    Connection,
    std::void_t<decltype(std::declval<Connection&>().send_text(
        std::declval<const char*>(), std::size_t(0),
        std::declval<std::function<void(int)>>()))>> : std::true_type {};

/// Subtracts @p bytes from the shared control counter, never going below zero.
/// Completion callbacks can run after close() has already zeroed the counter,
/// and a failing send settles a message that another path already cleared.
void release_control_bytes(std::atomic<std::size_t>& counter,
                           std::size_t bytes) {
  std::size_t current = counter.load(std::memory_order_relaxed);
  while (current >= bytes) {
    if (counter.compare_exchange_weak(current, current - bytes,
                                      std::memory_order_relaxed)) {
      return;
    }
  }
  counter.store(0, std::memory_order_relaxed);
}

}  // namespace

ws_transport::ws_transport(uvcpp::uvcpp_ws_connection* conn,
                           std::string peer_ip, unsigned int peer_port)
    : peer_ip_(std::move(peer_ip)), peer_port_(peer_port) {
  link_->conn.store(conn, std::memory_order_release);
  if (conn == nullptr) link_->closed.store(true, std::memory_order_release);
}

ws_transport::~ws_transport() = default;

bool ws_transport::is_open() const {
  // Deliberately does not dereference the connection: this runs from worker
  // posts too, while the app loop may be recycling it. The close latch is the
  // authoritative "can this session still send" bit.
  return !link_->closed.load(std::memory_order_acquire);
}

bool ws_transport::send_text(const std::string& text) {
  // Every text message on this session is a control message. Go through the
  // channel overload so the untyped path used by the browser proxy still gets
  // the write window and control accounting.
  return send_text(transport_channel::control, text);
}

bool ws_transport::send_binary(const uint8_t* data, std::size_t len) {
  // Same for the untyped binary path: classify by MOLK packet header so video,
  // audio and file bytes reach the channel whose share they belong to instead
  // of entering the socket queue unbounded.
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

bool ws_transport::admit_channel(transport_channel channel, std::size_t len) {
  // A websocket write queue holds whole messages, so a viewer that reads
  // slower than the host encodes makes it grow without limit: every queued
  // message is latency, and a control message sent now waits behind all of
  // them (a display switch or a clipboard sync that lands seconds late).
  // Bound every channel the way the TCP / relay / QUIC writers do: video is
  // dropped (the viewer asks for a fresh keyframe), a file chunk is refused
  // so the pull loop retries the same offset, and control/audio may use the
  // whole window before the peer counts as gone.
  switch (ws_write_admit(channel, len, pending_bytes())) {
    case ws_write_action::accept:
      return true;
    case ws_write_action::drop_video:
      dropped_video_.fetch_add(1, std::memory_order_relaxed);
      return false;
    case ws_write_action::refuse_file:
      return false;
    case ws_write_action::close_policy:
      // A reliable channel that cannot get into the whole window means the
      // peer stopped reading; close like the TCP and relay writers do.
      close(transport_close::policy, "websocket send backlog exceeded");
      return false;
  }
  return false;
}

bool ws_transport::send_binary(transport_channel channel, const uint8_t* data,
                               std::size_t len) {
  if (!admit_channel(channel, len)) return false;
  return send_bytes(false, reinterpret_cast<const char*>(data), len,
                    channel == transport_channel::control ? len : 0);
}

bool ws_transport::send_text(transport_channel channel,
                             const std::string& text) {
  if (!admit_channel(channel, text.size())) return false;
  return send_bytes(true, text.data(), text.size(),
                    channel == transport_channel::control ? text.size() : 0);
}

std::size_t ws_transport::video_backlog_bytes() const {
  return pending_bytes();
}

std::size_t ws_transport::control_backlog_bytes() const {
  return control_backlog_->load(std::memory_order_relaxed);
}

uint64_t ws_transport::take_video_drops() {
  return dropped_video_.exchange(0, std::memory_order_relaxed);
}

std::size_t ws_transport::pending_bytes() const {
  // Same order as send_bytes(): the close latch is authoritative, and the
  // pointer is only dereferenced while the connection is still open.
  if (link_->closed.load(std::memory_order_acquire)) return 0;
  uvcpp::uvcpp_ws_connection* conn =
      link_->conn.load(std::memory_order_acquire);
  if (conn == nullptr || !conn->is_open()) return 0;
  const std::size_t queued =
      connection_pending_send_bytes<uvcpp::uvcpp_ws_connection>(*conn);
  // Frames a write already completed for are only in the kernel's send
  // buffer, where connection_pending_send_bytes() cannot see them. Count them too:
  // otherwise a viewer that reads slowly lets megabytes of video queue in the
  // kernel ahead of every control message and file chunk.
  return queued + connection_kernel_queue_bytes(*conn);
}

bool ws_transport::send_bytes(bool text, const char* data, std::size_t len,
                              std::size_t control_bytes) {
  if (link_->closed.load(std::memory_order_acquire)) return false;

  uvcpp::uvcpp_ws_connection* conn =
      link_->conn.load(std::memory_order_acquire);
  if (conn == nullptr) {
    link_->closed.store(true, std::memory_order_release);
    return false;
  }
  // `send_data` compresses before it looks at the connection state, so a
  // pointer to a retired (or about to be recycled) connection must not reach
  // it. Retired-but-not-recycled is still safe to query; detach right away so
  // this is also the last time we touch it.
  if (!conn->is_open()) {
    detach();
    return false;
  }

  int rc = 0;
  if constexpr (accepts_send_callback<uvcpp::uvcpp_ws_connection>::value) {
    if (control_bytes > 0) {
      control_backlog_->fetch_add(control_bytes, std::memory_order_relaxed);
      // The connection always settles the callback, including the paths that
      // fail the send synchronously (retired, no TCP client, broken send
      // channel), so the counter is released exactly once either way.
      auto counter = control_backlog_;
      auto on_done = [counter, control_bytes](int) {
        release_control_bytes(*counter, control_bytes);
      };
      rc = text ? conn->send_text(data, len, std::move(on_done))
                : conn->send_binary(data, len, std::move(on_done));
    } else {
      rc = text ? conn->send_text(data, len) : conn->send_binary(data, len);
    }
  } else {
    rc = text ? conn->send_text(data, len) : conn->send_binary(data, len);
  }
  if (rc < 0) {
    // The connection refused the frame. Do not walk into it again on the next
    // push tick: latch closed and let the session teardown clean up.
    detach();
    log_send_failed(text ? "text" : "binary", rc);
    return false;
  }
  return true;
}

void ws_transport::close(int code, const std::string& reason) {
  // Stop every future send before touching libuvcpp. A locally initiated close
  // does **not** produce an on_close callback, so this is the only place that
  // can drop the pointer on this path.
  link_->closed.store(true, std::memory_order_release);
  control_backlog_->store(0, std::memory_order_relaxed);
  uvcpp::uvcpp_ws_connection* conn =
      link_->conn.exchange(nullptr, std::memory_order_acq_rel);
  if (conn == nullptr) return;
  conn->close(static_cast<uvcpp::ws_close_code>(code), reason);
}

void ws_transport::detach() {
  // Drop the pointer first: a concurrent reader that checks the latch after
  // loading the pointer sees a null in either order. Pending control messages
  // are gone with the connection, and their completion callbacks only subtract
  // from a counter that is already zero.
  link_->conn.store(nullptr, std::memory_order_release);
  link_->closed.store(true, std::memory_order_release);
  control_backlog_->store(0, std::memory_order_relaxed);
}

void ws_transport::log_send_failed(const char* kind, int rc) {
  const std::uint64_t now = now_ms();
  std::uint64_t last =
      last_send_failed_log_ms_.load(std::memory_order_relaxed);
  if (last != 0 && now >= last && now - last < kSendFailedLogIntervalMs) {
    return;
  }
  last_send_failed_log_ms_.store(now, std::memory_order_relaxed);
  diag().log(diag_level::warn, "transport.send_failed", "websocket send rejected",
             {{"peer", peer_ip_},
              {"kind", kind},
              {"rc", std::to_string(rc)}});
}

void ws_transport::set_handlers(text_handler on_text, binary_handler on_binary,
                                close_handler on_close) {
  text_ = std::move(on_text);
  binary_ = std::move(on_binary);
  close_ = std::move(on_close);

  uvcpp::uvcpp_ws_connection* conn =
      link_->conn.load(std::memory_order_acquire);
  if (conn == nullptr || link_->closed.load(std::memory_order_acquire)) return;

  // Capture a weak reference, never `this`: libuvcpp keeps these closures on
  // the connection, and the connection is recycled on a later loop turn --
  // possibly after the session (and this wrapper) has gone away. Locking makes
  // a late callback a no-op instead of a use-after-free.
  std::weak_ptr<ws_transport> weak = weak_from_this();
  conn->on_text([weak](const std::string& text) {
    if (auto self = weak.lock()) {
      if (self->text_) self->text_(text);
    }
  });
  conn->on_binary([weak](const uint8_t* data, std::size_t len) {
    if (auto self = weak.lock()) {
      if (self->binary_) self->binary_(data, len);
    }
  });
  conn->on_close([weak](uvcpp::ws_close_code code, const std::string& reason) {
    if (auto self = weak.lock()) {
      // Keep `self` alive across the user handler: the handler normally drops
      // the last session reference, which destroys the controller that owns
      // this wrapper. The local shared_ptr is what lets us finish the call
      // safely.
      self->link_->closed.store(true, std::memory_order_release);
      self->link_->conn.store(nullptr, std::memory_order_release);
      self->control_backlog_->store(0, std::memory_order_relaxed);
      close_handler handler = std::move(self->close_);
      self->text_ = nullptr;
      self->binary_ = nullptr;
      if (handler) handler(static_cast<int>(code), reason);
    }
  });
  // A protocol error also terminates the connection, but libuvcpp reports it
  // through on_error and deliberately suppresses on_close (the close
  // notification is "how the peer left", not "we rejected its frame"). Route
  // it through the same close handler so the session is torn down instead of
  // lingering until the idle reaper.
  conn->on_error([weak](int code, const std::string& reason) {
    if (auto self = weak.lock()) {
      self->link_->closed.store(true, std::memory_order_release);
      self->link_->conn.store(nullptr, std::memory_order_release);
      self->control_backlog_->store(0, std::memory_order_relaxed);
      close_handler handler = std::move(self->close_);
      self->text_ = nullptr;
      self->binary_ = nullptr;
      if (handler) handler(code, reason);
    }
  });

  // The TCP client is alive for as long as the session is; installing an
  // observer here covers every close path, including those that libuvcpp
  // initiates itself (server shutdown) and therefore does not report through
  // on_close. The observer only touches the shared state, so it is safe even
  // if this wrapper has already been destroyed.
  std::shared_ptr<link_state> link = link_;
  if (uvcpp::uvcpp_tcp_client* tcp = conn->get_tcp_client()) {
    tcp->add_close_observer([link]() {
      link->conn.store(nullptr, std::memory_order_release);
      link->closed.store(true, std::memory_order_release);
    });
  }
  // The upgrade may already have retired the connection before the handler
  // ran (the close observer above only fires from now on).
  if (!conn->is_open()) detach();
}

}  // namespace molink
