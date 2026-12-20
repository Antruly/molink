// The framework-side extended-CONNECT WebSocket session (`web_ws_transport`,
// used by the host for browser viewers over h2/h3) used to hand every message
// to libuvcpp with no write window, unlike the h1/h2/h3 connection adapters.
// This runs the real adapter on a loopback h2c WebSocket served by
// uvcpp_web_app::websocket_connect(); the client stops pumping its event loop
// after the handshake:
//
//   * video fills only its 256 KiB share and the frame that crosses it is
//     refused and counted as a drop without closing the link;
//   * a whole 256 KiB file chunk still fits beside saturated video, the next
//     is refused;
//   * a control text message and an audio packet still fit in the reserve;
//   * everything accepted arrives once the client reads again.
//
// The pending bytes come from `uvcpp_web_ws_session::pending_send_bytes()`,
// which only libuvcpp releases that ship the framework-level probe expose; on
// older archives the adapter compiles to the same window with a zero backlog,
// so the test skips (77) rather than failing on them.

#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <cstdio>
#include <cstring>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include <uvcpp/uvcpp_config.h>

#ifndef MOLINK_HAVE_H2_WS
#define MOLINK_HAVE_H2_WS 0
#endif

#if MOLINK_HAVE_H2_WS && UVCPP_NGHTTP2_ENABLE && UVCPP_WEBAPP_ENABLE

#include <handle/uvcpp_loop.h>
#include <http2/uvcpp_h2_connection.h>
#include <http2/uvcpp_h2_ws_connection.h>
#include <net/uvcpp_tcp_client.h>
#include <web/uvcpp_http_common.h>
#include <webapp/uvcpp_log.h>
#include <webapp/uvcpp_web_app.h>
#include <webapp/uvcpp_web_ws.h>

#include "transport/web_ws_transport.h"
#include "protocol/frame_packet.h"
#include "transport/ws_send_window.h"

namespace {

int g_failures = 0;

void expect(bool ok, const char* what) {
  if (!ok) {
    ++g_failures;
    std::fprintf(stderr, "FAIL: %s\n", what);
  }
}

using namespace molink;
using namespace uvcpp;

constexpr std::size_t kKiB = 1024;
constexpr std::size_t kVideoFrame = 63u * kKiB;
constexpr std::size_t kFileChunk = 256u * kKiB;
constexpr std::size_t kVideoShare =
    kRelayWebSocketWindowBytes - kRelayWebSocketReserveBytes -
    kRelayWebSocketFileShareBytes;
constexpr const char* kPingText = "{\"type\":\"ping\"}";

void fill_payload(uint8_t* out, std::size_t len, uint32_t seed) {
  uint64_t state = 0x9e3779b97f4a7c15ull ^ (static_cast<uint64_t>(seed) << 32);
  for (std::size_t i = 0; i < len; ++i) {
    state ^= state << 13;
    state ^= state >> 7;
    state ^= state << 17;
    out[i] = static_cast<uint8_t>(state >> 24);
  }
}

std::vector<uint8_t> make_bytes(std::size_t total, uint32_t seed) {
  std::vector<uint8_t> bytes(total);
  fill_payload(bytes.data(), bytes.size(), seed);
  return bytes;
}

std::vector<uint8_t> make_packet(protocol::packet_type type, std::size_t total,
                                 uint32_t seed) {
  const std::size_t header = protocol::kPacketHeaderSize;
  protocol::packet packet;
  packet.type = static_cast<uint8_t>(type);
  packet.payload.resize(total - header);
  fill_payload(packet.payload.data(), packet.payload.size(), seed);
  std::vector<uint8_t> bytes;
  std::string error;
  if (!protocol::encode_packet(packet, bytes, error)) {
    std::fprintf(stderr, "encode failed: %s\n", error.c_str());
    std::exit(2);
  }
  return bytes;
}

struct sink {
  std::mutex mutex;
  int text = 0;
  int binary = 0;
  std::size_t binary_bytes = 0;
};

struct actions {
  int video_accepted = 0;
  bool video_refused = false;
  bool file_first = false;
  bool file_second = false;
  bool control_text = false;
  bool audio = false;
  bool legacy_video = true;
  bool legacy_file = true;
  uint64_t legacy_drops = 0;
  uint64_t drops = 0;
  /// Control bytes still queued right after the sends, before the loop turns.
  std::size_t control_backlog_while_stalled = 0;
};

/// Server side: a real uvcpp_web_app serving the extended-CONNECT handler,
/// wrapping the framework session in web_ws_transport on its loop thread.
struct web_server {
  uvcpp_web_app app;
  std::mutex mutex;
  std::shared_ptr<web_ws_transport> transport;
  std::atomic<bool> ready{false};

  int start() {
    app.set_host("127.0.0.1")
        .set_port(0)
        .set_access_log(false)
        .set_log_level(log_level::WARN)
        .set_h2c_enabled(true);
    app.websocket_connect(
        "/ws/session",
        [this](uvcpp_web_ws_request& ws, uvcpp_web_ws_session& s) {
          auto t = std::make_shared<web_ws_transport>("http2");
          t->set_peer(ws.peer_ip(), ws.peer_port());
          t->set_handlers(
              [](const std::string&) {}, [](const uint8_t*, std::size_t) {},
              [](int, const std::string&) {});
          t->attach(&s);
          {
            std::lock_guard<std::mutex> lock(mutex);
            transport = t;
          }
          ready.store(true);
        });
    if (app.start_background() != 0) return -1;
    return app.bound_port();
  }

  void stop() {
    app.stop();
    app.join();
  }
};

// Client side: connects the h2c WebSocket and receives messages. While
// @p paused the loop does not run, so nothing drains the stream or sends
// WINDOW_UPDATEs, and the server-side writer has to hold its backlog.
void run_client(int port, std::atomic<bool>& paused, std::atomic<bool>& stop,
                std::atomic<bool>& connected, sink& seen) {
  uvcpp_loop loop;
  uvcpp_tcp_client client(&loop);
  std::unique_ptr<uvcpp_h2_connection> cli_h2;
  std::unique_ptr<uvcpp_h2_ws_connection> cli_ws;
  int rc = client.connect("127.0.0.1", port, [&](int status) {
    if (status != 0) return;
    cli_h2.reset(new uvcpp_h2_connection(&client, /*server_side=*/false));
    uvcpp_h2_session::callbacks h2cbs;
    uvcpp_h2_connection::callbacks cc;
    cc.on_disconnect = [&](uvcpp_h2_connection&) {};
    if (cli_h2->start(h2cbs, cc) != 0) cli_h2.reset();
  });
  if (rc != 0) return;

  while (!stop.load()) {
    if (paused.load()) {
      std::this_thread::sleep_for(std::chrono::milliseconds(1));
      continue;
    }
    if (cli_ws == nullptr && cli_h2 != nullptr) {
      uvcpp_h2_ws_connection::callbacks wc;
      wc.on_text = [&seen](const std::string&) {
        std::lock_guard<std::mutex> lock(seen.mutex);
        ++seen.text;
      };
      wc.on_binary = [&seen](const uint8_t*, std::size_t len) {
        std::lock_guard<std::mutex> lock(seen.mutex);
        ++seen.binary;
        seen.binary_bytes += len;
      };
      cli_ws = uvcpp_h2_ws_connection::connect(*cli_h2, "/ws/session",
                                               "127.0.0.1", wc);
      if (cli_ws != nullptr) connected.store(true);
    }
    client.run(UV_RUN_NOWAIT);
    std::this_thread::sleep_for(std::chrono::milliseconds(1));
  }
  if (cli_ws) cli_ws->close();
  client.close();
}

}  // namespace

int main() {
  if (!exposes_pending_send_bytes<uvcpp::uvcpp_web_ws_session>::value) {
    std::printf(
        "SKIP: this libuvcpp has no web ws session pending_send_bytes() "
        "probe\n");
    return 77;
  }

  web_server server;
  const int port = server.start();
  if (port <= 0) {
    std::printf("SKIP: no free loopback port for the web app server\n");
    return 77;
  }

  std::atomic<bool> paused{false};
  std::atomic<bool> client_stop{false};
  std::atomic<bool> client_connected{false};
  sink seen;
  std::thread client_thread([&] {
    run_client(port, paused, client_stop, client_connected, seen);
  });

  const auto ready_deadline =
      std::chrono::steady_clock::now() + std::chrono::seconds(10);
  while ((!server.ready.load() || !client_connected.load()) &&
         std::chrono::steady_clock::now() < ready_deadline) {
    std::this_thread::sleep_for(std::chrono::milliseconds(2));
  }
  expect(server.ready.load() && client_connected.load(),
         "the web app session pairs with the h2c websocket client");

  if (server.ready.load() && client_connected.load()) {
    // Stall the viewer: it stops running its loop, so the stream window does
    // not refill while the host writes.
    paused.store(true);
    std::this_thread::sleep_for(std::chrono::milliseconds(100));

    actions result;
    std::atomic<bool> done{false};
    server.app.post([&] {
      std::shared_ptr<web_ws_transport> transport;
      {
        std::lock_guard<std::mutex> lock(server.mutex);
        transport = server.transport;
      }
      if (transport) {
        const std::vector<uint8_t> video = make_bytes(kVideoFrame, 1);
        for (int i = 0; i < 64; ++i) {
          if (!transport->send_binary(transport_channel::video, video.data(),
                                      video.size())) {
            result.video_refused = true;
            break;
          }
          ++result.video_accepted;
        }
        const std::vector<uint8_t> file = make_bytes(kFileChunk, 2);
        result.file_first = transport->send_binary(transport_channel::file,
                                                   file.data(), file.size());
        result.file_second = transport->send_binary(
            transport_channel::file, file.data(), file.size());
        result.control_text = transport->send_text(
            transport_channel::control, kPingText);
        const std::vector<uint8_t> audio = make_bytes(128, 3);
        result.audio = transport->send_binary(transport_channel::audio,
                                              audio.data(), audio.size());
        result.drops = transport->take_video_drops();
        // The browser proxy still uses the untyped API. With the window full of
        // the real shares, a video packet sent that way has to hit the video
        // share (refused and counted as a drop) and a file packet the bulk
        // limit, instead of sneaking into the queue unbounded.
        const std::vector<uint8_t> legacy_video =
            make_packet(protocol::packet_type::frame, kVideoFrame, 4);
        result.legacy_video = transport->send_binary(legacy_video.data(),
                                                     legacy_video.size());
        const std::vector<uint8_t> legacy_file =
            make_packet(protocol::packet_type::file_data, kFileChunk, 5);
        result.legacy_file = transport->send_binary(legacy_file.data(),
                                                    legacy_file.size());
        result.legacy_drops = transport->take_video_drops();
        // No loop turn has run since these sends, so the control message has
        // not been written yet and must still be counted.
        result.control_backlog_while_stalled =
            transport->control_backlog_bytes();
      }
      done.store(true);
    });
    const auto actions_deadline =
        std::chrono::steady_clock::now() + std::chrono::seconds(10);
    while (!done.load() && std::chrono::steady_clock::now() < actions_deadline) {
      std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }
    expect(done.load(), "the transport send plan runs to completion");

    std::printf("web ws backlog: video %d frames, drops %llu\n",
                result.video_accepted,
                static_cast<unsigned long long>(result.drops));
    expect(result.video_accepted > 0, "some video frames fit the share");
    expect(result.video_accepted * kVideoFrame <= kVideoShare + kVideoFrame,
           "video fills only its share of the websocket window");
    expect(result.video_refused,
           "the frame that crosses the video share is refused");
    expect(result.file_first,
           "a 256 KiB file chunk fits beside saturated video");
    expect(!result.file_second,
           "the next file chunk is refused at the bulk limit");
    expect(result.control_text,
           "a control message still fits in the reserve");
    expect(result.audio, "an audio packet may use the remaining window");
    expect(result.drops >= 1,
           "the refused video frame is counted as a drop");
    expect(!result.legacy_video,
           "an untyped video send is refused at the video share");
    expect(!result.legacy_file,
           "an untyped file send is refused at the bulk limit");
    expect(result.legacy_drops == 1,
           "an untyped refused video frame is counted as a drop");
    std::printf("web ws backlog: control %zu B queued while the viewer is "
                "stalled\n",
                result.control_backlog_while_stalled);
    expect(result.control_backlog_while_stalled == std::strlen(kPingText),
           "the control backlog counts the control message until it is "
           "written");

    // Resume the viewer: everything accepted has to arrive.
    paused.store(false);
    const auto drain_deadline =
        std::chrono::steady_clock::now() + std::chrono::seconds(20);
    const int want_binary = result.video_accepted + 2;
    int got_text = 0;
    int got_binary = 0;
    for (;;) {
      {
        std::lock_guard<std::mutex> lock(seen.mutex);
        got_text = seen.text;
        got_binary = seen.binary;
      }
      if (got_binary >= want_binary && got_text >= 1) break;
      if (std::chrono::steady_clock::now() >= drain_deadline) break;
      std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }
    expect(got_text == 1, "the accepted control message is delivered once");
    expect(got_binary == want_binary,
           "every accepted video, file and audio message arrives once");

    const auto backlog_deadline =
        std::chrono::steady_clock::now() + std::chrono::seconds(5);
    std::size_t backlog_after_drain = 0;
    for (;;) {
      auto sampled = std::make_shared<std::atomic<int>>(-1);
      server.app.post([&server, sampled] {
        std::shared_ptr<web_ws_transport> transport;
        {
          std::lock_guard<std::mutex> lock(server.mutex);
          transport = server.transport;
        }
        sampled->store(transport
                           ? static_cast<int>(
                                 transport->control_backlog_bytes())
                           : 0);
      });
      const auto sample_deadline =
          std::chrono::steady_clock::now() + std::chrono::seconds(2);
      while (sampled->load() < 0 &&
             std::chrono::steady_clock::now() < sample_deadline) {
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
      }
      if (sampled->load() >= 0) {
        backlog_after_drain = static_cast<std::size_t>(sampled->load());
      }
      if (backlog_after_drain == 0 ||
          std::chrono::steady_clock::now() >= backlog_deadline) {
        break;
      }
      std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
    std::printf("web ws backlog: control backlog %zu B after drain\n",
                backlog_after_drain);
    expect(backlog_after_drain == 0,
           "the control backlog clears once the control message is written");
  }

  client_stop.store(true);
  paused.store(false);
  client_thread.join();
  server.stop();
  std::printf("web ws transport backlog: %d failure(s)\n", g_failures);
  return g_failures == 0 ? 0 : 1;
}

#else  // !(MOLINK_HAVE_H2_WS && UVCPP_NGHTTP2_ENABLE && UVCPP_WEBAPP_ENABLE)

int main() {
  std::printf("SKIP: libuvcpp was built without HTTP/2 or webapp support\n");
  return 77;
}

#endif
