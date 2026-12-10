#pragma once

#include <cstddef>
#include <cstdint>
#include <functional>
#include <string>

namespace molink {

/// Close codes used by the session layer. WebSocket transports pass them
/// through (1000/1001/1008); stream transports map them to their own close or
/// reset semantics.
///
/// `ice_failed` sits in the application-private WebSocket range (4000-4999)
/// so a viewer can tell "the P2P path died, reconnect through the relay" from
/// every other reason by number alone. It used to be a `going_away` close with
/// the English text "ICE path failed", and the web page compared that exact
/// string: any wording change silently disabled the relay fallback. Keep the
/// text for older viewers, but treat the code as the contract.
namespace transport_close {
inline constexpr int normal = 1000;
inline constexpr int going_away = 1001;
inline constexpr int policy = 1008;
inline constexpr int ice_failed = 4001;
}  // namespace transport_close

/// Logical traffic classes. A transport implementation may map these classes
/// to different physical paths (for example a WebRTC video track and a QUIC
/// file stream). The legacy text/binary methods remain the compatibility API.
enum class transport_channel : uint8_t {
  control,
  video,
  audio,
  file,
};

/// Physical capabilities advertised by a transport. The defaults describe the
/// legacy single reliable path and let newer transports opt into independent
/// channel delivery incrementally.
struct transport_capabilities {
  bool independent_control = false;
  bool independent_video = false;
  bool independent_audio = false;
  bool independent_file = false;
  bool unreliable_video = false;
};

/// Transport-independent view of one authenticated session channel.
///
/// The session controller only needs text control messages, binary MOLK
/// packets, peer identity and a way to close. WebSocket is the first
/// implementation; a TCP/QUIC transport can implement the same surface and
/// reuse the controller unchanged.
///
/// Threading: all methods are called on the app loop thread that owns the
/// underlying socket. `set_handlers` installs callbacks that are also invoked
/// on that thread.
class session_transport {
 public:
  using text_handler = std::function<void(const std::string&)>;
  using binary_handler = std::function<void(const uint8_t*, std::size_t)>;
  using close_handler = std::function<void(int code, const std::string& reason)>;

  virtual ~session_transport() = default;

  /// The wire protocol carrying this session ("websocket", "quic", "udp",
  /// "tcp"). This is what the welcome reports as `transport` and what the UI
  /// labels next to the path.
  virtual const char* name() const = 0;
  /// How the bytes reach the peer, independent of the wire protocol:
  /// "direct" (the peer connected to this core), "p2p" (ICE-selected UDP
  /// between two cores) or "relay" (a directory relays the session). A relay
  /// can carry any protocol, so this must not be inferred from name().
  virtual const char* path() const { return "direct"; }
  virtual std::string peer_ip() const = 0;
  virtual unsigned int peer_port() const = 0;
  /// The wire protocol that actually carries this session's control messages
  /// and file bytes. That is `name()` for almost every transport; a composite
  /// one (switchable_transport keeps files on the relay after the video moved
  /// to ICE) overrides it so the data-plane log names the real carrier.
  virtual const char* data_carrier() const { return name(); }
  /// The path that carrier takes ("direct", "p2p", "relay"), for the same
  /// composite transports. Defaults to path().
  virtual const char* data_carrier_path() const { return path(); }
  virtual transport_capabilities capabilities() const {
    return transport_capabilities();
  }

  virtual bool is_open() const = 0;
  virtual bool send_text(const std::string& text) = 0;
  virtual bool send_binary(const uint8_t* data, std::size_t len) = 0;

  /// Sends a packet on a logical channel. Legacy transports intentionally
  /// default to the existing binary path; specialized transports can override
  /// this method to route video, files and control independently.
  virtual bool send_binary(transport_channel channel, const uint8_t* data,
                           std::size_t len) {
    (void)channel;
    return send_binary(data, len);
  }

  /// Sends a control message. This overload gives future transports an
  /// explicit control boundary while preserving the old text API.
  virtual bool send_text(transport_channel channel, const std::string& text) {
    (void)channel;
    return send_text(text);
  }

  /// Video frames this transport discarded locally since the last call
  /// (budget or backlog). The session layer adds them to the pipeline's
  /// `dropped` summary; a transport with no local video queue reports zero.
  virtual uint64_t take_video_drops() { return 0; }

  /// Bytes currently queued for the video channel. The push clock uses this to
  /// throttle the tile rate before a backlog turns into latency. Transports
  /// that hand bytes straight to the socket without a local queue report zero
  /// (their backpressure shows up as a refused send or viewer feedback).
  virtual std::size_t video_backlog_bytes() const { return 0; }

  /// Bytes currently held on the reliable control channel because the write
  /// window was full (terminal output, clipboard sync, open/exit notices).
  /// A non-zero value means this viewer is behind on traffic that cannot be
  /// dropped: the session is still alive, but its control stream is late.
  /// Transports with no reliable control queue report zero.
  virtual std::size_t control_backlog_bytes() const { return 0; }

  virtual void close(int code, const std::string& reason) = 0;

  /// Installs the inbound handlers. Passing empty handlers is allowed and
  /// detaches the previous ones (used by the controller during teardown).
  virtual void set_handlers(text_handler on_text, binary_handler on_binary,
                            close_handler on_close) = 0;
};

}  // namespace molink
