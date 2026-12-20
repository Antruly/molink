// The QUIC relay stream (quic_relay_transport) shares the raw-stream write
// queue budget with the TCP relay: video fills only its own share of the
// 8 MiB window, one 256 KiB file chunk still fits beside saturated video,
// control keeps its reserve, and a refused video frame must not close the
// relay link. This test starts a real loopback QUIC relay endpoint (ALPN
// "molink-relay"), answers the JSON handshake with relay-ready, then stops
// reading the stream and lets the client queue fill up.
#include <uvcpp/uvcpp_config.h>

#include <cstdio>

#if !UVCPP_QUIC_ENABLE
int main() {
  std::printf("SKIP: libuvcpp was built without QUIC\n");
  return 77;
}
#else

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <memory>
#include <string>
#include <thread>
#include <vector>

#include <handle/uvcpp_loop.h>
#include <net/uvcpp_net_read.h>
#include <quic/uvcpp_quic_connection.h>
#include <quic/uvcpp_quic_server.h>
#include <ssl/uvcpp_ssl_context.h>

#include "protocol/frame_packet.h"
#include "tls_identity.h"
#include "transport/quic_relay_transport.h"
#include "transport/relay_write_budget.h"

namespace {

int g_failures = 0;

void expect(bool ok, const char* what) {
  if (!ok) {
    ++g_failures;
    std::fprintf(stderr, "FAIL: %s\n", what);
  }
}

using namespace molink;
namespace protocol = molink::protocol;

constexpr std::size_t kVideoSize = 256u * 1024u;
constexpr std::size_t kFileChunk = 256u * 1024u;
constexpr std::size_t kVideoLimit = kRelayStreamBacklogBytes -
                                    kRelayStreamReserveBytes -
                                    kRelayStreamFileShareBytes;

std::vector<uint8_t> make_packet(protocol::packet_type type,
                                 std::size_t total) {
  protocol::packet packet;
  packet.type = static_cast<uint8_t>(type);
  packet.payload.assign(total - protocol::kPacketHeaderSize, 0x5a);
  std::vector<uint8_t> bytes;
  std::string error;
  if (!protocol::encode_packet(packet, bytes, error)) {
    std::fprintf(stderr, "encode failed: %s\n", error.c_str());
    std::exit(2);
  }
  return bytes;
}

struct relay_endpoint_state {
  int64_t stream_id = -1;
  std::string handshake;
  bool answered = false;
  bool connection_closed = false;
};

}  // namespace

int main() {
  using namespace uvcpp;

  const std::string dir = "/tmp/molink-quic-relay-backlog";
  std::error_code ignored;
  std::filesystem::create_directories(dir, ignored);
  const molink::tls_identity identity =
      molink::load_or_create_tls_identity(dir, "molink-quic-relay-backlog");
  if (!identity.ok()) {
    std::printf("SKIP: no TLS identity: %s\n", identity.error.c_str());
    return 77;
  }

  uvcpp_loop loop;
  if (loop.init() != 0) {
    std::fprintf(stderr, "FAIL: cannot create the event loop\n");
    return 1;
  }

  uvcpp_ssl_context server_tls(tls_mode::SERVER);
  if (!server_tls.load_certificate_file(identity.cert_path) ||
      !server_tls.load_private_key_file(identity.key_path)) {
    std::printf("SKIP: the test certificate/key pair cannot be loaded\n");
    loop.loop_close();
    return 77;
  }
  server_tls.set_alpn_select_protos({"molink-relay"});

  auto endpoint = std::make_shared<relay_endpoint_state>();
  uvcpp_quic_server server(&loop);
  server.set_ssl_context(&server_tls);
  server.set_alpn_select_protos({"molink-relay"});
  if (server.bind("127.0.0.1", 0) != 0) {
    std::fprintf(stderr, "FAIL: cannot bind the QUIC relay endpoint\n");
    loop.loop_close();
    return 1;
  }
  const int listen_status = server.listen(
      [endpoint](uvcpp_quic_connection* connection) {
        if (connection == nullptr) return;
        uvcpp_quic_connection::callbacks callbacks;
        callbacks.on_stream_open = [endpoint](uvcpp_quic_connection&,
                                              int64_t stream_id) {
          if (endpoint->stream_id < 0) endpoint->stream_id = stream_id;
        };
        callbacks.on_read = [endpoint](uvcpp_quic_connection& conn,
                                       int64_t stream_id,
                                       const net_read_result& result) {
          if (result.event != net_read_event::DATA) return;
          if (stream_id != endpoint->stream_id) return;
          // After the handshake reply the endpoint never reads again: the
          // client's own write queue has to bound what it accepts.
          if (endpoint->answered) return;
          endpoint->handshake.append(result.data, result.size);
          if (endpoint->handshake.size() > 4096) return;
          if (endpoint->handshake.find('\n') == std::string::npos) return;
          endpoint->answered = true;
          const char ready[] = "{\"type\":\"relay-ready\"}\n";
          conn.write_stream(stream_id, ready, sizeof(ready) - 1, false);
        };
        callbacks.on_close = [endpoint](uvcpp_quic_connection&, int) {
          endpoint->connection_closed = true;
        };
        connection->set_callbacks(callbacks);
      });
  if (listen_status != 0) {
    std::fprintf(stderr, "FAIL: cannot listen on the QUIC relay endpoint\n");
    loop.loop_close();
    return 1;
  }
  const int port = server.configured_port();

  {
    auto transport = std::make_shared<quic_relay_transport>(
        "127.0.0.1", port, "connect-1", "token-1", identity.cert_path, &loop,
        quic_relay_transport::post_fn{});
    bool ready = false;
    bool closed = false;
    std::string close_reason;
    transport->set_handlers(
        [](const std::string&) {},
        [](const uint8_t*, std::size_t) {},
        [&](int, const std::string& reason) {
          closed = true;
          close_reason = reason;
        });
    transport->set_ready_handler([&] { ready = true; });
    transport->start();

    const auto deadline =
        std::chrono::steady_clock::now() + std::chrono::seconds(10);
    while (!ready && !closed &&
           std::chrono::steady_clock::now() < deadline) {
      loop.run(UV_RUN_NOWAIT);
      std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }
    expect(ready, "the QUIC relay transport pairs over the loopback handshake");
    expect(!closed, "pairing leaves the QUIC relay link open");

    if (ready && !closed) {
      // Let the handshake write complete so the queue starts empty.
      for (int i = 0; i < 50; ++i) {
        loop.run(UV_RUN_NOWAIT);
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
      }

      // Port forwarding tags forward-open as text on the file channel. The
      // QUIC relay has to accept it on that lane instead of refusing
      // everything that is not control, and must not count it as control
      // backlog.
      const std::string forward_open = "{\"type\":\"forward-open\",\"stream\":1}";
      expect(transport->send_text(transport_channel::file, forward_open),
             "a file-channel text is accepted on the QUIC relay");
      for (int i = 0; i < 50; ++i) {
        loop.run(UV_RUN_NOWAIT);
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
      }
      expect(transport->control_backlog_bytes() == 0,
             "file-channel text is not reported as control backlog");

      const std::vector<uint8_t> video =
          make_packet(protocol::packet_type::frame, kVideoSize);
      const std::vector<uint8_t> file =
          make_packet(protocol::packet_type::file_data, kFileChunk);

      std::size_t accepted = 0;
      // Do not pump the loop while filling: the write completions stay
      // pending, so the accepted frames land in the transport queue at
      // exactly the advertised sizes. Video's share stops at kVideoLimit.
      while (accepted < 64 &&
             transport->send_binary(transport_channel::video, video.data(),
                                    video.size())) {
        ++accepted;
      }
      expect(accepted == kVideoLimit / kVideoSize,
             "video fills exactly its share of the relay window");
      expect(transport->video_backlog_bytes() == kVideoLimit,
             "the video backlog equals the accepted frames");
      expect(transport->control_backlog_bytes() == 0,
             "video backlog is not reported as control backlog");
      expect(!closed, "a refused video frame does not close the relay link");

      // The refused frame must not have consumed room: one full file chunk
      // still fits, then a small control message inside control's reserve.
      expect(transport->send_binary(transport_channel::file, file.data(),
                                    file.size()),
             "a 256 KiB file chunk fits beside saturated video");
      expect(!transport->send_text(transport_channel::file,
                                   "{\"type\":\"forward-close\"}"),
             "a file-channel text past the file window is refused");
      expect(transport->control_backlog_bytes() == 0,
             "a queued file chunk is not reported as control backlog");
      const std::string ping = "{\"type\":\"ping\"}";
      expect(transport->send_text(ping),
             "control still fits after video and the file chunk");
      // What the stats panel reads for this session: the reliable control
      // packet waiting behind the video and file writes on the relay stream.
      expect(transport->control_backlog_bytes() ==
                 protocol::kPacketHeaderSize + ping.size(),
             "the control backlog reports the control bytes waiting on the QUIC relay");
      expect(transport->take_video_drops() >= 1,
             "the refused video frame is counted as a drop");

      expect(!transport->send_binary(transport_channel::video, video.data(),
                                     video.size()),
             "the next video frame is still refused at the full window");
      expect(!closed, "refusing video never tears the relay session down");
    }
    if (closed && !close_reason.empty()) {
      std::fprintf(stderr, "relay closed early: %s\n", close_reason.c_str());
    }
    transport->close(1000, "done");
  }

  server.stop();
  loop.loop_close();
  std::printf("quic relay backlog: %d failure(s)\n", g_failures);
  return g_failures == 0 ? 0 : 1;
}

#endif
