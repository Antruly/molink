// The UDP datagram relay carries every channel in one paced send queue. Its
// bytes were bounded as a whole, but with no channel split a large video frame
// filled the queue and a control message queued behind hundreds of its
// fragments; a file chunk could find no room at all. This test runs a real
// udp_relay_transport against a loopback UDP relay endpoint that answers the
// JSON handshake with relay-ready, then stops the event loop while the
// transport queue fills. It checks:
//
//   * video fills only its share of the 8 MiB window and the next frame is
//     refused and counted as a drop without closing the relay link;
//   * one 256 KiB file chunk still fits beside saturated video, a second one
//     does not;
//   * control and audio still fit in their reserve;
//   * after the loop resumes, a control text sent while the queue is full
//     reaches the relay before the queued video fragments behind it.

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
#include <handle/uvcpp_udp.h>
#include <uvcpp/uvcpp_buf.h>

#include "platform/socket.h"
#include "transport/relay_write_budget.h"
#include "transport/udp_relay_transport.h"

namespace {

int g_failures = 0;

void expect(bool ok, const char* what) {
  if (!ok) {
    ++g_failures;
    std::fprintf(stderr, "FAIL: %s\n", what);
  }
}

using namespace molink;

constexpr std::size_t kVideoFrame = 512u * 1024u;
constexpr std::size_t kFileChunk = 256u * 1024u;
constexpr const char kControlText[] = "{\"type\":\"udp-probe-ping\"}";

enum class relay_phase { handshake, drain };

}  // namespace

int main() {
  uvcpp::uvcpp_loop loop;
  if (loop.init() != 0) {
    std::fprintf(stderr, "FAIL: cannot create the event loop\n");
    return 1;
  }

  uvcpp::uvcpp_udp server(&loop);
  sockaddr_in bind_address{};
  bind_address.sin_family = AF_INET;
  bind_address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  bind_address.sin_port = 0;
  if (server.bind(reinterpret_cast<const sockaddr*>(&bind_address), 0) != 0) {
    std::fprintf(stderr, "FAIL: cannot bind the loopback relay endpoint\n");
    loop.loop_close();
    return 1;
  }
  sockaddr_in bound{};
  int bound_len = sizeof(bound);
  if (server.getsockname(reinterpret_cast<sockaddr*>(&bound), &bound_len) != 0) {
    std::fprintf(stderr, "FAIL: cannot read the loopback relay port\n");
    loop.loop_close();
    return 1;
  }
  const int port = ntohs(bound.sin_port);

  relay_phase phase = relay_phase::handshake;
  bool handshake_seen = false;
  bool control_seen = false;
  std::size_t received_bytes = 0;
  std::size_t control_offset = 0;
  std::size_t datagrams = 0;
  std::size_t fragments = 0;

  if (server.recv_start(
          [](uvcpp::uvcpp_handle*, std::size_t size, uv_buf_t* buf) {
            uvcpp::uvcpp_buf::alloc_buf(buf, size > 0 ? size : 2048);
          },
          [&](uvcpp::uvcpp_udp* udp, ssize_t nread, const uv_buf_t* buf,
              const sockaddr* addr, unsigned int) {
            if (nread > 0 && buf->base != nullptr && addr != nullptr) {
              ++datagrams;
              if (phase == relay_phase::handshake) {
                if (buf->base[0] == '{') {
                  handshake_seen = true;
                  static const char ready[] = "{\"type\":\"relay-ready\"}";
                  uv_buf_t out{};
                  out.base = const_cast<char*>(ready);
                  out.len = sizeof(ready) - 1;
                  udp->try_send(&out, 1, addr);
                }
              } else {
                const std::string payload(buf->base, nread);
                if (payload[0] == '\x02') ++fragments;
                if (payload[0] == '\x00' &&
                    payload.find("udp-probe-ping") != std::string::npos &&
                    !control_seen) {
                  control_seen = true;
                  control_offset = received_bytes + payload.size();
                }
                received_bytes += payload.size();
              }
            }
            if (buf->base != nullptr) {
              uvcpp::uvcpp_free_bytes(buf->base);
            }
          }) != 0) {
    std::fprintf(stderr, "FAIL: cannot receive on the loopback relay\n");
    loop.loop_close();
    return 1;
  }

  {
    auto transport = std::make_shared<udp_relay_transport>(
        "127.0.0.1", port, "connect-1", "token-1", &loop,
        udp_relay_transport::post_fn{});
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

    const auto ready_deadline =
        std::chrono::steady_clock::now() + std::chrono::seconds(5);
    while (!ready && !closed &&
           std::chrono::steady_clock::now() < ready_deadline) {
      loop.run(UV_RUN_NOWAIT);
      std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    expect(handshake_seen, "the relay endpoint saw the JSON handshake");
    expect(ready, "the udp relay transport pairs over the loopback handshake");
    expect(!closed, "pairing leaves the udp relay link open");

    if (ready && !closed) {
      // Stop the loop so the udp send requests stay queued and the transport's
      // own pacing queue fills up, as it does on a slow link.
      phase = relay_phase::drain;

      const std::vector<uint8_t> video(kVideoFrame, 0x5a);
      const std::vector<uint8_t> file(kFileChunk, 0x33);
      const std::vector<uint8_t> audio(256, 0x44);

      int frames = 0;
      while (frames < 64 &&
             transport->send_binary(transport_channel::video, video.data(),
                                    video.size())) {
        ++frames;
      }
      expect(frames >= 8, "video fills its share of the udp relay window");
      expect(transport->video_backlog_bytes() > 6u * 1024u * 1024u,
             "the video frames wait in the transport's pacing queue");
      const uint64_t drops = transport->take_video_drops();
      expect(drops >= 1,
             "the refused video frame is counted as a drop");
      expect(!closed, "refusing video never tears the udp relay down");

      expect(transport->send_binary(transport_channel::file, file.data(),
                                   file.size()),
             "a 256 KiB file chunk fits beside saturated video");
      expect(transport->control_backlog_bytes() == 0,
             "video and file bytes are not reported as control backlog");
      expect(!transport->send_binary(transport_channel::file, file.data(),
                                     file.size()),
             "a second file chunk is refused at the full window");
      expect(transport->send_text(transport_channel::control, kControlText),
             "control still fits in its reserve");
      // What the stats panel reads for this session: the control datagram
      // waiting behind the video fragments in the pacing queue.
      expect(transport->control_backlog_bytes() ==
                 std::strlen(kControlText) + 1u,
             "the control backlog reports the control datagram in the pacing "
             "queue");
      expect(transport->send_binary(transport_channel::audio, audio.data(),
                                   audio.size()),
             "audio still fits in its reserve");
      expect(!closed, "the queue limits leave the udp relay link open");

      const auto drain_deadline =
          std::chrono::steady_clock::now() + std::chrono::seconds(2);
      while (!control_seen &&
             std::chrono::steady_clock::now() < drain_deadline) {
        loop.run(UV_RUN_NOWAIT);
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
      }
      expect(control_seen, "the control text reaches the relay after draining");
      expect(transport->control_backlog_bytes() == 0,
             "the control backlog clears once the datagram is sent");
      if (control_seen) {
        expect(control_offset < 1024u * 1024u,
               "the control datagram is paced ahead of the queued video "
               "fragments");
      }
      std::printf(
          "udp relay backlog: video %d frames, drops %llu, queued %zu B\n",
          frames, static_cast<unsigned long long>(drops),
          transport->video_backlog_bytes());
      std::printf(
          "udp relay backlog: control text after %zu B of %zu B received "
          "(%zu datagrams, %zu fragments)\n",
          control_offset, received_bytes, datagrams, fragments);
    }
    if (closed && !close_reason.empty()) {
      std::fprintf(stderr, "udp relay closed early: %s\n",
                   close_reason.c_str());
    }
    transport->close(1000, "done");
  }

  loop.loop_close();
  std::printf("udp relay transport backlog: %d failure(s)\n", g_failures);
  return g_failures == 0 ? 0 : 1;
}
