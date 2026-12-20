// The raw-stream relay write queue (TCP relay, and QUIC relay through the same
// budget) carries every channel of the session in one FIFO. Its bytes are
// bounded, but without a channel split a saturating video stream could fill
// the whole window and make the next packet tear the relay down, and a file
// chunk would be left without headroom. This test runs a real
// relay_stream_transport against a loopback TCP relay endpoint that answers
// the handshake and then stops reading, and checks:
//
//   * video fills only its own share of the 8 MiB window, and the frame that
//     crosses it is refused without closing the link (the session asks for a
//     keyframe instead);
//   * one 256 KiB file chunk still fits in the space video must leave free;
//   * a control message still fits inside its reserve;
//   * the refused video frame is counted as a drop for the pipeline summary.

#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <memory>
#include <string>
#include <thread>
#include <vector>

#include <handle/uvcpp_loop.h>

#include "platform/socket.h"
#include "protocol/frame_packet.h"
#include "transport/relay_stream_transport.h"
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

constexpr std::size_t kVideoSize = 512u * 1024u;
constexpr std::size_t kFileChunk = 256u * 1024u;
constexpr std::size_t kVideoLimit =
    kRelayStreamBacklogBytes - kRelayStreamReserveBytes -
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

platform::socket_handle make_listener(int* port_out) {
  platform::socket_handle fd = ::socket(AF_INET, SOCK_STREAM, 0);
  if (fd == platform::invalid_socket) return platform::invalid_socket;
  platform::set_reuse_address(fd);
  sockaddr_in addr{};
  addr.sin_family = AF_INET;
  addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  addr.sin_port = 0;
  if (::bind(fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != 0 ||
      ::listen(fd, 1) != 0) {
    platform::close_socket(fd);
    return platform::invalid_socket;
  }
  platform::socket_length len = sizeof(addr);
  if (::getsockname(fd, reinterpret_cast<sockaddr*>(&addr), &len) != 0) {
    platform::close_socket(fd);
    return platform::invalid_socket;
  }
  *port_out = ntohs(addr.sin_port);
  return fd;
}

/// Accepts one relay connection, reads the JSON handshake line, answers
/// `relay-ready`, then only holds the socket open without reading: the client
/// kernel buffers fill and the transport's own queue has to bound the rest.
void serve_relay(platform::socket_handle listen_fd, std::atomic<bool>& stop) {
  sockaddr_in peer{};
  platform::socket_length peer_len = sizeof(peer);
  const platform::socket_handle client =
      ::accept(listen_fd, reinterpret_cast<sockaddr*>(&peer), &peer_len);
  if (client == platform::invalid_socket) return;
  std::string line;
  char buffer[512];
  while (line.find('\n') == std::string::npos) {
    const int got = static_cast<int>(
        ::recv(client, buffer, static_cast<int>(sizeof(buffer)), 0));
    if (got <= 0) break;
    line.append(buffer, static_cast<std::size_t>(got));
    if (line.size() > 4096) break;
  }
  const char ready[] = "{\"type\":\"relay-ready\"}\n";
  ::send(client, ready, static_cast<int>(sizeof(ready) - 1), 0);
  while (!stop.load()) {
    std::this_thread::sleep_for(std::chrono::milliseconds(20));
  }
  platform::close_socket(client);
}

}  // namespace

int main() {
  uvcpp::uvcpp_loop loop;
  if (loop.init() != 0) {
    std::fprintf(stderr, "FAIL: cannot create the event loop\n");
    return 1;
  }

  if (!platform::socket_system_ready()) {
    std::fprintf(stderr, "FAIL: socket subsystem unavailable\n");
    loop.loop_close();
    return 1;
  }

  int port = 0;
  const platform::socket_handle listen_fd = make_listener(&port);
  if (listen_fd == platform::invalid_socket) {
    std::fprintf(stderr, "FAIL: cannot listen on loopback\n");
    loop.loop_close();
    return 1;
  }
  std::atomic<bool> stop{false};
  std::thread server(serve_relay, listen_fd, std::ref(stop));

  {
    auto transport = std::make_shared<relay_stream_transport>(
        "tcp", "127.0.0.1", port, "connect-1", "token-1", "", /*secure=*/false,
        &loop, relay_stream_transport::post_fn{});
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

    const auto deadline = std::chrono::steady_clock::now() +
                          std::chrono::seconds(5);
    while (!ready && !closed &&
           std::chrono::steady_clock::now() < deadline) {
      loop.run(UV_RUN_NOWAIT);
      std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }
    expect(ready, "the relay transport pairs over the loopback handshake");
    expect(!closed, "pairing leaves the relay link open");

    if (ready && !closed) {
      // Let the handshake write complete so the queue starts empty.
      for (int i = 0; i < 20; ++i) {
        loop.run(UV_RUN_NOWAIT);
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
      }

      // Port forwarding tags forward-open as text on the file channel. The
      // raw-stream relay has to accept it on that lane instead of refusing
      // everything that is not control, and must not count it as control
      // backlog.
      const std::string forward_open = "{\"type\":\"forward-open\",\"stream\":1}";
      expect(transport->send_text(transport_channel::file, forward_open),
             "a file-channel text is accepted on the raw-stream relay");
      for (int i = 0; i < 20; ++i) {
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
      // Do not pump the loop while filling: the first frame stays in the
      // writer, so the accepted frames land in the transport queue at exactly
      // the advertised size. Video's share stops at kVideoLimit.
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
      expect(!transport->send_text(transport_channel::file, "{\"type\":\"forward-close\"}"),
             "a file-channel text past the file window is refused");
      expect(transport->control_backlog_bytes() == 0,
             "a queued file chunk is not reported as control backlog");
      const std::string ping = "{\"type\":\"ping\"}";
      expect(transport->send_text(ping),
             "control still fits after video and the file chunk");
      // What the stats panel reads for this session: the reliable control
      // packet waiting behind the video and file bytes in the relay queue.
      expect(transport->control_backlog_bytes() ==
                 protocol::kPacketHeaderSize + ping.size(),
             "the control backlog reports the control bytes waiting in the relay queue");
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

  stop.store(true);
  platform::shutdown_socket(listen_fd);
  platform::close_socket(listen_fd);
  server.join();
  loop.loop_close();
  std::printf("relay stream backlog: %d failure(s)\n", g_failures);
  return g_failures == 0 ? 0 : 1;
}
