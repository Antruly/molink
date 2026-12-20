// WebTransport loopback (Phase 5).
//
// A WebTransport client opens a session against a host that accepts one, and
// both halves of the transport are exercised: the reliable bidirectional
// stream carries MOLK packets (a JSON hello and a binary ping, echoed back),
// and the H3 datagram path carries a fragmented frame that has to reassemble
// byte for byte.
//
// Needs libuvcpp built with HTTP/3 and WebTransport; otherwise it skips.
#include <uvcpp/uvcpp_config.h>

#include <cstdio>

#if !UVCPP_QUIC_ENABLE || !UVCPP_HTTP3_ENABLE
int main() {
  std::printf("SKIP: libuvcpp was built without QUIC/HTTP3\n");
  return 77;
}
#else

#include <cstdio>
#include <cstring>
#include <filesystem>
#include <memory>
#include <string>
#include <type_traits>
#include <utility>
#include <vector>

#include <handle/uvcpp_loop.h>
#include <handle/uvcpp_timer.h>
#include <http3/uvcpp_h3_connection.h>
#include <http3/uvcpp_h3_wt_session.h>
#include <quic/uvcpp_quic_client.h>
#include <quic/uvcpp_quic_server.h>
#include <ssl/uvcpp_ssl_context.h>

#include "protocol/frame_packet.h"
#include "tls_identity.h"
#include "transport/wt_transport.h"

namespace {

int g_failures = 0;

void expect(bool ok, const char* what) {
  if (!ok) {
    ++g_failures;
    std::fprintf(stderr, "FAIL: %s\n", what);
  }
}

/// A MOLK packet big enough to need fragmentation.
std::vector<uint8_t> video_packet() {
  molink::protocol::packet packet;
  packet.type = static_cast<uint8_t>(molink::protocol::packet_type::frame);
  packet.payload.resize(3000);
  for (std::size_t i = 0; i < packet.payload.size(); ++i) {
    packet.payload[i] = static_cast<uint8_t>((i * 13 + 5) & 0xff);
  }
  std::vector<uint8_t> bytes;
  std::string error;
  molink::protocol::encode_packet(packet, bytes, error);
  return bytes;
}

std::vector<uint8_t> payload_packet(molink::protocol::packet_type type,
                                    std::size_t payload_size, uint8_t fill) {
  molink::protocol::packet packet;
  packet.type = static_cast<uint8_t>(type);
  packet.payload.assign(payload_size, fill);
  std::vector<uint8_t> bytes;
  std::string error;
  molink::protocol::encode_packet(packet, bytes, error);
  return bytes;
}

/// Does the h3 connection expose stream_pending_bytes()? Older libuvcpp
/// archives do not; the reliable-window assertions only run where the probe
/// exists (and covers raw WebTransport streams).
template <typename Connection, typename = void>
struct has_stream_pending_probe : std::false_type {};
template <typename Connection>
struct has_stream_pending_probe<
    Connection,
    std::void_t<decltype(std::declval<const Connection&>()
                             .stream_pending_bytes(int64_t{0}))>>
    : std::true_type {};

}  // namespace

int main() {
  using namespace uvcpp;

  const std::string dir = "/tmp/molink-wt-loopback";
  std::error_code ignored;
  std::filesystem::create_directories(dir, ignored);
  const molink::tls_identity identity =
      molink::load_or_create_tls_identity(dir, "molink-wt-loopback");
  if (!identity.ok()) {
    std::printf("SKIP: no TLS identity: %s\n", identity.error.c_str());
    return 77;
  }

  uvcpp_loop loop;
  expect(loop.init() == 0, "loop init");

  bool server_saw_hello = false;
  bool client_saw_welcome = false;
  bool server_saw_datagram = false;
  bool server_datagram_ok = false;
  bool server_saw_audio = false;
  bool server_saw_file = false;
  bool finished = false;

  const std::vector<uint8_t> frame = video_packet();
  // One audio packet on the same datagram path, tagged audio.
  molink::protocol::packet audio;
  audio.type = static_cast<uint8_t>(molink::protocol::packet_type::audio);
  audio.payload.assign(600, 0x11);
  std::vector<uint8_t> audio_frame;
  {
    std::string error;
    molink::protocol::encode_packet(audio, audio_frame, error);
  }

  auto finish = [&] {
    if (finished) return;
    finished = true;
    loop.stop();
  };

  // ---- server ----
  uvcpp_ssl_context server_tls(tls_mode::SERVER);
  expect(server_tls.load_certificate_file(identity.cert_path),
         "server loads its certificate");
  expect(server_tls.load_private_key_file(identity.key_path),
         "server loads its key");
  server_tls.set_alpn_select_protos({"h3"});

  uvcpp_quic_server server(&loop);
  server.set_ssl_context(&server_tls);
  server.set_alpn_select_protos({"h3"});
  const int bind_rc = server.bind("127.0.0.1", 0);
  expect(bind_rc == 0, "server binds");


  std::unique_ptr<uvcpp_h3_connection> server_h3;
  std::unique_ptr<uvcpp_h3_wt_session> server_wt;
  std::shared_ptr<molink::wt_transport> server_link;

  const int listen_rc = server.listen([&](uvcpp_quic_connection* connection) {
           server_h3 = std::make_unique<uvcpp_h3_connection>(connection, true);
           server_h3->set_h3_datagram_enabled(true);
           uvcpp_h3_connection::callbacks callbacks;
           callbacks.on_connect_request =
               [&](uvcpp_h3_connection& h3, const h3_request& request) {
                 if (request.protocol != "webtransport") return;
                 uvcpp_h3_wt_session::callbacks wt_callbacks;
                 wt_callbacks.on_open = [&](uvcpp_h3_wt_session& session) {
                   server_link = std::make_shared<molink::wt_transport>(
                       "webtransport");
                   // on_open runs inside accept(); server_wt is still empty.
                   server_link->attach(&session);
                   server_link->attach_connection(server_h3.get());
                   server_link->set_handlers(
                       [&](const std::string& text) {
                         server_saw_hello =
                             text.find("\"hello\"") != std::string::npos;
                         if (server_link) {
                           server_link->send_text(
                               "{\"type\":\"welcome\",\"protocol\":1}");
                         }
                       },
                       [&](const uint8_t* data, std::size_t len) {
                         molink::protocol::packet packet;
                         std::string error;
                         if (molink::protocol::decode_packet(data, len, packet,
                                                             error)) {
                           if (packet.type == static_cast<uint8_t>(
                                                  molink::protocol::packet_type::audio)) {
                             server_saw_audio = true;
                             return;
                           }
                           if (packet.type == static_cast<uint8_t>(
                                                  molink::protocol::packet_type::file_data)) {
                             server_saw_file = true;
                             return;
                           }
                           server_link->send_binary(data, len);
                         }
                       },
                       [&](int, const std::string&) {});
                 };
                 wt_callbacks.on_stream = [&](uvcpp_h3_wt_session&,
                                             uvcpp_h3_wt_stream& stream,
                                             bool bidi) {
                  server_link->attach_peer_stream(&stream);
                };
                wt_callbacks.on_datagram = [&](uvcpp_h3_wt_session&,
                                                const uint8_t* data,
                                                std::size_t len) {
                   if (!server_link) return;
                   server_saw_datagram = true;
                   const std::size_t before = server_link->frames_received();
                   server_link->feed_datagram(data, len);
                   if (server_link->frames_received() > before) {
                     server_datagram_ok = true;
                   }
                 };
                 server_wt =
                     uvcpp_h3_wt_session::accept(h3, request, wt_callbacks);
                };
           server_h3->start(callbacks);
         });
  expect(listen_rc == 0, "server listens");
  // A port-0 bind resolves its real port only once the listener is up.
  const int port = server.configured_port();

  // ---- client ----
  uvcpp_ssl_context client_tls(tls_mode::CLIENT);
  client_tls.set_verify_mode(tls_verify_mode::PEER);
  expect(client_tls.load_ca_file(identity.cert_path),
         "client trusts the device certificate");
  client_tls.set_alpn_protos({"h3"});

  std::unique_ptr<uvcpp_h3_connection> client_h3;
  std::unique_ptr<uvcpp_h3_wt_session> client_wt;
  uvcpp_h3_wt_stream* client_stream = nullptr;
  uvcpp_h3_wt_stream* client_file = nullptr;

  uvcpp_quic_client client(&loop);
  client.set_ssl_context(&client_tls);
  client.set_alpn_protos({"h3"});
  const int rc = client.connect("127.0.0.1", port, [&](int status) {
    if (status != 0) {
      std::fprintf(stderr, "client handshake failed (%d)\n", status);
      finish();
      return;
    }
    uvcpp_quic_connection* connection = client.connection();
    if (connection == nullptr) {
      finish();
      return;
    }
    client_h3 = std::make_unique<uvcpp_h3_connection>(connection, false);
    // Both peers have to announce SETTINGS_H3_DATAGRAM; the host does the same
    // in h3_ws_listener before the session is created.
    client_h3->set_h3_datagram_enabled(true);
    uvcpp_h3_connection::callbacks callbacks;
    client_h3->start(callbacks);

    uvcpp_h3_wt_session::callbacks wt_callbacks;
    wt_callbacks.on_open = [&](uvcpp_h3_wt_session& session) {
      client_stream = session.open_bidi_stream();
      client_file = session.open_bidi_stream();
      if (client_stream != nullptr) {
        client_stream->on_data([&](const uint8_t* data, std::size_t len) {
          molink::protocol::packet packet;
          std::string error;
          if (!molink::protocol::decode_packet(data, len, packet, error)) return;
          if (packet.type ==
              static_cast<uint8_t>(molink::protocol::packet_type::control)) {
            const std::string text(packet.payload.begin(), packet.payload.end());
            client_saw_welcome = text.find("\"welcome\"") != std::string::npos;
          }
        });
      }
      // The reliable stream is opened by the host; pick it up from on_stream.
    };
    wt_callbacks.on_stream = [&](uvcpp_h3_wt_session&,
                                 uvcpp_h3_wt_stream& stream, bool bidi) {
      std::printf("client: stream %lld bidi=%d\n",
                  static_cast<long long>(stream.stream_id()), bidi ? 1 : 0);
      if (!bidi || client_stream != nullptr) return;
      client_stream = &stream;
      stream.on_data([&](const uint8_t* data, std::size_t len) {
        molink::protocol::packet packet;
        std::string error;
        if (!molink::protocol::decode_packet(data, len, packet, error)) return;
        if (packet.type ==
            static_cast<uint8_t>(molink::protocol::packet_type::control)) {
          const std::string text(packet.payload.begin(), packet.payload.end());
          client_saw_welcome = text.find("\"welcome\"") != std::string::npos;
        }
      });
    };
  
    client_wt =
        uvcpp_h3_wt_session::connect(*client_h3, "/wt", "127.0.0.1",
                                     wt_callbacks);
  });

  // Simple drive loop: run the loop in slices and act from here.
  const auto start = std::chrono::steady_clock::now();
  bool sent_hello = false;
  bool sent_frame = false;
  bool sent_file = false;
  while (!finished) {
    loop.run(UV_RUN_NOWAIT);
    const auto now = std::chrono::steady_clock::now();
    if (!sent_hello && client_stream != nullptr && client_h3) {
      molink::protocol::packet hello;
      hello.type = static_cast<uint8_t>(molink::protocol::packet_type::control);
      const std::string text = "{\"type\":\"hello\",\"token\":\"test\"}";
      hello.payload.assign(text.begin(), text.end());
      std::vector<uint8_t> bytes;
      std::string error;
      if (molink::protocol::encode_packet(hello, bytes, error)) {
        client_stream->write(bytes.data(), bytes.size());
        sent_hello = true;
      }
    }
    if (!sent_file && client_wt && client_file != nullptr && server_saw_hello) {
      // A file packet on its own stream: tag byte, then MOLK.
      const uint8_t tag = 0x02;
      client_file->write(&tag, 1);
      molink::protocol::packet chunk;
      chunk.type =
          static_cast<uint8_t>(molink::protocol::packet_type::file_data);
      chunk.payload.assign(128, 0x33);
      std::vector<uint8_t> bytes;
      std::string error;
      if (molink::protocol::encode_packet(chunk, bytes, error)) {
        client_file->write(bytes.data(), bytes.size());
        sent_file = true;
      }
    }
    if (!sent_frame && client_wt && server_saw_hello) {
      const auto fragments = molink::fragment_frame(
          molink::datagram_channel::video, frame.data(), frame.size(), 1);
      for (const auto& fragment : fragments) {
        client_wt->send_datagram(fragment.bytes.data(), fragment.bytes.size());
      }
      const auto audio = molink::fragment_frame(
          molink::datagram_channel::audio, audio_frame.data(),
          audio_frame.size(), 1);
      for (const auto& fragment : audio) {
        client_wt->send_datagram(fragment.bytes.data(), fragment.bytes.size());
      }
      sent_frame = true;
    }
    if (server_saw_hello && client_saw_welcome && server_datagram_ok) finish();
    if (now - start > std::chrono::seconds(10)) finish();
  }

  expect(server_saw_hello, "the host receives the control packet");
  expect(client_saw_welcome, "the client receives the control reply");
  expect(server_saw_datagram, "a datagram reaches the host");
  expect(server_datagram_ok, "the fragmented frame reassembles");
  expect(server_saw_audio, "an audio datagram reaches the host");
  expect(server_saw_file, "a file packet arrives on its own stream");

  // Egress accounting: the loop is stopped, so the QUIC datagram queue fills
  // once the congestion window blocks. Frames the queue refuses must be
  // counted as drops (the host feeds take_video_drops() into its QoS and the
  // pipeline's dropped summary), and the read must reset the counter.
  expect(server_link && server_link->take_video_drops() == 0,
         "no video drops before the queue is saturated");
  const std::vector<uint8_t> big_frame(200 * 1024, 0x5a);
  int refused = 0;
  for (int i = 0; i < 12; ++i) {
    if (!server_link->send_binary(molink::transport_channel::video,
                                  big_frame.data(), big_frame.size())) {
      ++refused;
    }
  }
  const uint64_t drops = server_link ? server_link->take_video_drops() : 0;
  std::printf("wt backlog: video refused %d of 12 frames, drops %llu\n",
              refused, static_cast<unsigned long long>(drops));
  expect(refused > 0, "the datagram queue refuses video once it is full");
  expect(drops > 0, "a refused video frame is counted as a drop");
  if (server_link) {
    expect(server_link->take_video_drops() == 0,
           "take_video_drops resets the counter");
  }

  // Reliable-stream windows: with the h3 pending-bytes probe (covering the raw
  // WebTransport streams) the file stream stops at its share and an oversize
  // video frame on the control stream is refused and counted as a drop. The
  // loop is still stopped, so nothing drains.
  if (server_link && has_stream_pending_probe<uvcpp_h3_connection>::value) {
    // Port forwarding tags forward-open as text on the file channel: it has
    // to go onto the file stream (the sum of both streams grows, the control
    // backlog does not) instead of being refused or borrowing control.
    const std::string forward_open =
        "{\"type\":\"forward-open\",\"stream\":1,\"host\":\"127.0.0.1\","
        "\"port\":22}";
    const std::size_t control_before = server_link->control_backlog_bytes();
    const std::size_t backlog_before = server_link->video_backlog_bytes();
    const bool file_text_ok =
        server_link->send_text(molink::transport_channel::file, forward_open);
    const std::size_t file_text_backlog = server_link->video_backlog_bytes();
    const std::size_t file_text_control = server_link->control_backlog_bytes();
    std::printf("wt file text: accepted=%d backlog=%zu->%zu B control=%zu->%zu B\n",
                file_text_ok ? 1 : 0, backlog_before, file_text_backlog,
                control_before, file_text_control);
    expect(file_text_ok,
           "a file-channel text is accepted on the peer's file stream");
    expect(file_text_backlog > backlog_before,
           "file-channel text queues on the file stream");
    expect(file_text_control == control_before,
           "file-channel text does not grow the control backlog");

    const std::vector<uint8_t> file_chunk = payload_packet(
        molink::protocol::packet_type::file_data, 200 * 1024, 0x44);
    int file_ok = 0;
    int file_refused = 0;
    std::size_t file_pending = 0;
    for (int i = 0; i < 8; ++i) {
      if (server_link->send_binary(molink::transport_channel::file,
                                   file_chunk.data(), file_chunk.size())) {
        ++file_ok;
        file_pending += file_chunk.size();
      } else {
        ++file_refused;
      }
    }
    // The file stream has its own window and the control stream is empty here:
    // the backlog has to report the file bytes too, not just the control
    // stream, or the stats panel and the tile pressure check see zero while a
    // file transfer is waiting.
    const std::size_t file_backlog = server_link->video_backlog_bytes();
    std::printf("wt reliable: file chunks accepted %d, refused %d, backlog=%zu B\n",
                file_ok, file_refused, file_backlog);
    expect(file_ok > 0, "a file chunk fits the file share");
    expect(file_refused > 0, "file chunks are refused past the file share");
    expect(file_backlog >= file_pending,
           "the backlog includes the bytes queued on the file stream");
    expect(server_link->take_video_drops() == 0,
           "a refused file chunk is not counted as a video drop");
    const std::size_t file_only_control_backlog =
        server_link->control_backlog_bytes();
    std::printf("wt reliable: file-only control backlog=%zu B\n",
                file_only_control_backlog);
    expect(file_pending > 0 &&
               file_only_control_backlog + file_pending <= file_backlog,
           "file stream bytes are not reported as control backlog");

    // The untyped binary path must classify by the MOLK header: with the file
    // share full and the control stream empty, a legacy send of a file_data
    // packet has to hit the file window (refused), not control.
    const bool legacy_file_ok =
        server_link->send_binary(file_chunk.data(), file_chunk.size());
    std::printf("wt legacy: legacy file accepted=%d\n",
                legacy_file_ok ? 1 : 0);
    expect(!legacy_file_ok,
           "legacy binary send routes a file packet to the file window");
    expect(server_link->take_video_drops() == 0,
           "a refused legacy file packet is not counted as a video drop");

    const std::vector<uint8_t> control_chunk = payload_packet(
        molink::protocol::packet_type::control, 80 * 1024, 0x55);
    int control_ok = 0;
    for (int i = 0; i < 4; ++i) {
      if (server_link->send_binary(molink::transport_channel::control,
                                   control_chunk.data(),
                                   control_chunk.size())) {
        ++control_ok;
      }
    }
    // A frame too large for datagrams rides the reliable control stream.
    const std::vector<uint8_t> oversize_video = payload_packet(
        molink::protocol::packet_type::frame, 300 * 1024, 0x66);
    const bool video_accepted = server_link->send_binary(
        molink::transport_channel::video, oversize_video.data(),
        oversize_video.size());
    const uint64_t drops = server_link->take_video_drops();
    const std::size_t backlog = server_link->video_backlog_bytes();
    std::printf(
        "wt reliable: control %d accepted, oversize video accepted=%d, "
        "drops=%llu, backlog=%zu B\n",
        control_ok, video_accepted ? 1 : 0,
        static_cast<unsigned long long>(drops), backlog);
    expect(control_ok == 4, "control packets fit under the shared window");
    expect(!video_accepted,
           "an oversize video frame is refused past its share");
    expect(drops == 1, "the refused video frame is counted as a drop");

    // Same frame through the untyped path: it must land on the video share
    // and be refused/counted, not squeezed onto the control stream's free
    // space.
    const bool legacy_video_accepted = server_link->send_binary(
        oversize_video.data(), oversize_video.size());
    const uint64_t legacy_drops = server_link->take_video_drops();
    std::printf("wt legacy: legacy oversize video accepted=%d, drops=%llu\n",
                legacy_video_accepted ? 1 : 0,
                static_cast<unsigned long long>(legacy_drops));
    expect(!legacy_video_accepted,
           "legacy binary send routes a frame packet to the video share");
    expect(legacy_drops == 1,
           "a refused legacy video frame is counted as a drop");
    expect(backlog >= file_pending +
                          static_cast<std::size_t>(control_ok) *
                              control_chunk.size(),
           "the video backlog sums the control and file streams");
    const std::size_t control_backlog = server_link->control_backlog_bytes();
    std::printf("wt reliable: control backlog=%zu B\n", control_backlog);
    expect(control_backlog >=
               static_cast<std::size_t>(control_ok) * control_chunk.size(),
           "the control backlog reports the bytes waiting on the control "
           "stream");
    expect(control_backlog < backlog,
           "the control backlog excludes the file stream");

    int control_refused = 0;
    for (int i = 0; i < 5; ++i) {
      if (!server_link->send_binary(molink::transport_channel::control,
                                    control_chunk.data(),
                                    control_chunk.size())) {
        ++control_refused;
      }
    }
    std::printf("wt reliable: control refused %d, open=%d\n", control_refused,
                server_link->is_open() ? 1 : 0);
    expect(control_refused > 0,
           "a control packet past the whole window is refused");
    expect(!server_link->is_open(),
           "the session closes once control overruns the window");
  } else if (server_link) {
    std::printf("SKIP reliable window: no stream_pending_bytes probe\n");
  }

  server_wt.reset();
  server_h3.reset();
  client_wt.reset();
  client_h3.reset();
  server.stop();
  std::printf("%d failure(s)\n", g_failures);
  return g_failures == 0 ? 0 : 1;
}

#endif
