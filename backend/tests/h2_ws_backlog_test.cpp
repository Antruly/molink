// The h2 WebSocket adapter (`h2_ws_transport`, RFC 8441 extended CONNECT)
// used to hand every message to libuvcpp with no write window: a viewer that
// stopped reading let video queue without bound ahead of control and file
// chunks. This runs the real adapter on a loopback h2c WebSocket pair whose
// client stops pumping its event loop after the handshake:
//
//   * video fills only its 256 KiB share and the frame that crosses it is
//     refused and counted as a drop without closing the link;
//   * a whole 256 KiB file chunk still fits beside saturated video, the next
//     is refused;
//   * a control text message and an audio packet still fit in the reserve;
//   * everything accepted arrives once the client reads again.
//
// The pending bytes come from `pending_send_bytes()`, which only libuvcpp
// releases that ship the h2 probe expose; on older archives the adapter
// compiles to the same window with a zero backlog, so the test skips (77)
// rather than failing on them.

#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <cstdio>
#include <cstring>
#include <future>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include <uvcpp/uvcpp_config.h>

#ifndef MOLINK_HAVE_H2_WS
#define MOLINK_HAVE_H2_WS 0
#endif

#if MOLINK_HAVE_H2_WS && UVCPP_NGHTTP2_ENABLE

#include <handle/uvcpp_loop.h>
#include <http2/uvcpp_h2_connection.h>
#include <http2/uvcpp_h2_ws_connection.h>
#include <net/uvcpp_tcp_client.h>
#include <net/uvcpp_tcp_server.h>
#include <web/uvcpp_http_common.h>
#include <web/uvcpp_http_request.h>

#include "transport/h2_ws_transport.h"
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
  /// Live reading updated on the loop thread while the viewer drains.
  std::atomic<std::size_t> control_backlog_live{0};
};

/// Server side: owns the loop h2_ws_transport sends on (the same thread rule
/// the real session handler follows). Once the transport exists the test
/// drives the send plan in one loop turn so no write can slip in between.
void run_server(std::promise<int> port_promise, std::atomic<bool>& running,
                std::atomic<bool>& server_ready,
                std::atomic<bool>& run_actions,
                std::atomic<bool>& actions_done, actions& result) {
  uvcpp_loop loop;
  uvcpp_tcp_server server(&loop);
  int bound = -1;
  for (int candidate = 39400; candidate < 39500; ++candidate) {
    if (server.bind("127.0.0.1", candidate) == 0) {
      bound = candidate;
      break;
    }
  }
  if (bound < 0) {
    port_promise.set_value(-1);
    return;
  }

  std::unique_ptr<uvcpp_h2_connection> srv_h2;
  std::unique_ptr<uvcpp_h2_ws_connection> srv_ws;
  std::shared_ptr<h2_ws_transport> transport;

  const int lrc = server.listen([&](uvcpp_tcp_client* client) {
    srv_h2.reset(new uvcpp_h2_connection(client, /*server_side=*/true));
    uvcpp_h2_session::callbacks h2cbs;
    h2cbs.on_request = [&](uvcpp_h2_session&, uvcpp_h2_stream& st, bool) {
      if (st.request.protocol != "websocket") return;
      uvcpp_h2_ws_connection::callbacks wc;
      wc.on_text = [](const std::string&) {};
      wc.on_binary = [](const uint8_t*, size_t) {};
      srv_ws = uvcpp_h2_ws_connection::accept(*srv_h2, st.stream_id,
                                              st.request, wc);
      if (srv_ws != nullptr) {
        transport = std::make_shared<h2_ws_transport>("127.0.0.1", bound);
        transport->attach(srv_ws.get());
        transport->set_handlers(
            [](const std::string&) {}, [](const uint8_t*, std::size_t) {},
            [](int, const std::string&) {});
        server_ready.store(true);
      }
    };
    uvcpp_h2_connection::callbacks cc;
    cc.on_disconnect = [&](uvcpp_h2_connection&) {
      srv_ws.reset();
      srv_h2.reset();
    };
    if (srv_h2->start(h2cbs, cc) != 0) {
      srv_h2.reset();
    }
  });
  if (lrc != 0) {
    port_promise.set_value(-1);
    return;
  }
  port_promise.set_value(bound);

  while (running.load()) {
    if (run_actions.load() && transport) {
      run_actions.store(false);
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
      result.file_second = transport->send_binary(transport_channel::file,
                                                  file.data(), file.size());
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
      // No loop turn has run since these sends, so the control message has not
      // been written yet and must still be counted.
      result.control_backlog_while_stalled =
          transport->control_backlog_bytes();
      actions_done.store(true);
    }
    if (transport) {
      result.control_backlog_live.store(transport->control_backlog_bytes());
    }
    server.run(UV_RUN_NOWAIT);
    std::this_thread::sleep_for(std::chrono::milliseconds(1));
  }
  if (transport) transport->close(transport_close::normal, "test done");
  server.stop();
}

/// Client side: connects the h2c WebSocket and receives messages. While
/// @p paused the loop does not run, so nothing drains the stream or sends
/// WINDOW_UPDATEs, and the server-side writer has to hold its backlog.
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
  using uvcpp::uvcpp_h2_ws_connection;
  if (!exposes_pending_send_bytes<uvcpp_h2_ws_connection>::value) {
    std::printf(
        "SKIP: this libuvcpp has no h2 ws pending_send_bytes() probe\n");
    return 77;
  }

  std::atomic<bool> running{true};
  std::atomic<bool> paused{false};
  std::atomic<bool> client_stop{false};
  std::atomic<bool> server_ready{false};
  std::atomic<bool> client_connected{false};
  std::atomic<bool> run_actions{false};
  std::atomic<bool> actions_done{false};
  sink seen;
  actions result;
  std::promise<int> port_promise;
  std::future<int> port_future = port_promise.get_future();
  std::thread server_thread([&] {
    run_server(std::move(port_promise), running, server_ready, run_actions,
               actions_done, result);
  });
  const int port = port_future.get();
  if (port < 0) {
    std::printf("SKIP: no free loopback port for the h2 pair\n");
    running = false;
    server_thread.join();
    return 77;
  }
  std::thread client_thread([&] {
    run_client(port, paused, client_stop, client_connected, seen);
  });

  const auto connected_deadline =
      std::chrono::steady_clock::now() + std::chrono::seconds(10);
  while ((!server_ready.load() || !client_connected.load()) &&
         std::chrono::steady_clock::now() < connected_deadline) {
    std::this_thread::sleep_for(std::chrono::milliseconds(2));
  }
  expect(server_ready.load() && client_connected.load(),
         "the h2 websocket pair completes the handshake");

  if (server_ready.load() && client_connected.load()) {
    // Stall the viewer: it stops running its loop, so the stream window does
    // not refill while the host writes.
    paused.store(true);
    std::this_thread::sleep_for(std::chrono::milliseconds(100));

    run_actions.store(true);
    const auto actions_deadline =
        std::chrono::steady_clock::now() + std::chrono::seconds(10);
    while (!actions_done.load() &&
           std::chrono::steady_clock::now() < actions_deadline) {
      std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }
    expect(actions_done.load(), "the transport send plan runs to completion");

    std::printf("h2 ws backlog: video %d frames, drops %llu\n",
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
    std::printf("h2 ws backlog: control %zu B queued while the viewer is "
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
    std::size_t backlog_after_drain = result.control_backlog_live.load();
    while (backlog_after_drain != 0 &&
           std::chrono::steady_clock::now() < backlog_deadline) {
      std::this_thread::sleep_for(std::chrono::milliseconds(2));
      backlog_after_drain = result.control_backlog_live.load();
    }
    std::printf("h2 ws backlog: control backlog %zu B after drain\n",
                backlog_after_drain);
    expect(backlog_after_drain == 0,
           "the control backlog clears once the control message is written");
  }

  client_stop.store(true);
  paused.store(false);
  client_thread.join();
  running.store(false);
  server_thread.join();
  std::printf("h2 ws transport backlog: %d failure(s)\n", g_failures);
  return g_failures == 0 ? 0 : 1;
}

#else  // !(MOLINK_HAVE_H2_WS && UVCPP_NGHTTP2_ENABLE)

int main() {
  std::printf("SKIP: libuvcpp was built without HTTP/2 support\n");
  return 77;
}

#endif
