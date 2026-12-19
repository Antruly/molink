#pragma once

#include <cstddef>
#include <cstdint>
#include <map>
#include <memory>
#include <string>
#include <vector>

#include "transport/session_transport.h"
#include "transport/wt_framing.h"

namespace uvcpp {
class uvcpp_h3_connection;
class uvcpp_h3_wt_session;
class uvcpp_h3_wt_stream;
}  // namespace uvcpp

namespace molink {

class stream_transport;

/// A WebTransport session as a session_transport (Phase 5).
///
/// Reliable traffic -- control, audio and file -- rides one bidirectional
/// stream as bare MOLK packets; the stream is a byte pipe, so both ends
/// delimit packets by the MOLK header's payload length, exactly like the QUIC
/// data stream.
///
/// Video rides H3 datagrams. They never head-of-line block the reliable
/// stream, which is what keeps a file transfer from delaying the picture.
class wt_transport final : public session_transport {
 public:
  explicit wt_transport(std::string peer = "webtransport");
  ~wt_transport() override;

  /// Takes the accepted session (not owned). The reliable stream is the one
  /// the peer opens; `attach_stream` wires it up when it arrives.
  void attach(uvcpp::uvcpp_h3_wt_session* session);

  /// The HTTP/3 connection carrying the session (not owned). Used for the
  /// per-stream pending bytes probe so the reliable streams can be bounded
  /// like every other transport's write window. Optional: without it (or
  /// with a libuvcpp that has no probe) the streams stay unbounded.
  void attach_connection(uvcpp::uvcpp_h3_connection* conn);

  /// Takes one of the peer's bidirectional streams. The first byte says which
  /// path it is: `kFileStreamTag` marks the file stream, anything else is the
  /// control stream.
  void attach_peer_stream(uvcpp::uvcpp_h3_wt_stream* stream);

  /// The session or its stream ended.
  void link_closed(int code, const std::string& reason);

  const char* name() const override { return "webtransport"; }
  const char* path() const override { return "direct"; }
  std::string peer_ip() const override;
  unsigned int peer_port() const override { return 0; }
  bool is_open() const override;
  bool send_text(const std::string& text) override;
  bool send_text(transport_channel channel, const std::string& text) override;
  bool send_binary(const uint8_t* data, std::size_t len) override;
  bool send_binary(transport_channel channel, const uint8_t* data,
                   std::size_t len) override;
  /// Video frames the WebTransport sender dropped locally: a datagram the
  /// QUIC queue refused (a big frame is many datagrams, so one refusal loses
  /// the whole picture) plus frames a bounded reliable writer refused.
  uint64_t take_video_drops() override;
  /// Bytes still queued on the reliable streams: the control stream (control
  /// text and oversize video frames) plus the file stream. The two streams
  /// have separate write windows, so a file transfer can be waiting with no
  /// control bytes pending; both count toward the viewer's backlog.
  std::size_t video_backlog_bytes() const override;
  /// Bytes waiting on the control stream alone: terminal output, clipboard
  /// replies and oversize video frames the peer has not acknowledged. The
  /// file stream has its own queue and is deliberately excluded, so a slow
  /// file transfer does not look like late control traffic.
  std::size_t control_backlog_bytes() const override;
  void close(int code, const std::string& reason) override;
  void set_handlers(text_handler on_text, binary_handler on_binary,
                    close_handler on_close) override;

  /// Called from the session callbacks.
  void feed_reliable(const uint8_t* data, std::size_t len);
  void feed_datagram(const uint8_t* data, std::size_t len);

  /// Frames reassembled from datagrams so far (diagnostics and tests).
  std::size_t frames_received() const { return frames_received_; }

 private:
  void deliver_close(int code, const std::string& reason);

  /// First byte of a peer-opened stream that marks it as the file path.
  static constexpr uint8_t kFileStreamTag = 0x02;

  void attach_control_stream(uvcpp::uvcpp_h3_wt_stream* stream);
  void attach_file_stream(uvcpp::uvcpp_h3_wt_stream* stream);
  void feed_file(const uint8_t* data, std::size_t len);

  /// True when one reliable write on @p stream may go out under its channel
  /// share (using the probe's pending bytes). False means refused (video
  /// drop / file retry); a control packet past the whole window closes the
  /// session with a reason, like the other bounded writers.
  bool admit_reliable(transport_channel channel,
                      const uvcpp::uvcpp_h3_wt_stream* stream, std::size_t len);
  /// Bytes queued on @p stream for the h3 connection's probe, 0 when no probe.
  std::size_t stream_pending(const uvcpp::uvcpp_h3_wt_stream* stream) const;

  std::string peer_;
  uvcpp::uvcpp_h3_wt_session* session_ = nullptr;
  uvcpp::uvcpp_h3_connection* h3_ = nullptr;
  uvcpp::uvcpp_h3_wt_stream* reliable_ = nullptr;
  uvcpp::uvcpp_h3_wt_stream* file_stream_ = nullptr;
  std::shared_ptr<stream_transport> stream_;
  std::shared_ptr<stream_transport> file_transport_;
  /// Video and audio have separate reassembly state: an audio datagram in the
  /// middle of a video frame must not tear either apart.
  datagram_reassembler video_reassembly_;
  datagram_reassembler audio_reassembly_;
  uint32_t next_frame_ = 1;
  std::size_t frames_received_ = 0;
  /// Video frames dropped locally since the last take_video_drops().
  uint64_t video_drops_ = 0;
  bool closed_ = false;
  bool close_delivered_ = false;

  text_handler text_;
  binary_handler binary_;
  close_handler close_;
};

}  // namespace molink
