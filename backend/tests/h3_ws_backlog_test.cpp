// The direct HTTP/3 WebSocket adapter (`h3_ws_transport`, RFC 9220 extended
// CONNECT served by the h3 WebSocket listener) shares the 640 KiB channel
// window of the other websocket writers, and since 0.12.557 it reports the
// control bytes still queued on the connection through
// `control_backlog_bytes()`. This runs the real adapter on a loopback h3
// WebSocket pair whose client stops pumping its event loop after the
// handshake:
//
//   * video fills only its 256 KiB share and the frame that crosses it is
//     refused and counted as a drop without closing the link;
//   * a whole 256 KiB file chunk still fits beside saturated video, the next
//     is refused;
//   * a control text message and an audio packet still fit in the reserve;
//   * the control backlog counts the control message until it is written and
//     clears once the stalled viewer reads again.
//
// The pending bytes come from `pending_send_bytes()`, which only libuvcpp
// releases that ship the h3 probe expose; on older archives the adapter
// compiles to the same window with a zero backlog, so the test skips (77)
// rather than failing on them.

#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <future>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include <uvcpp/uvcpp_config.h>

#ifndef MOLINK_HAVE_H3_WS
#define MOLINK_HAVE_H3_WS 0
#endif

#if MOLINK_HAVE_H3_WS && UVCPP_HTTP3_ENABLE && UVCPP_QUIC_ENABLE

#include <handle/uvcpp_loop.h>
#include <http3/uvcpp_h3_connection.h>
#include <http3/uvcpp_h3_ws_connection.h>
#include <http3/uvcpp_h3_ws_server.h>
#include <quic/uvcpp_quic_client.h>
#include <quic/uvcpp_quic_connection.h>
#include <ssl/uvcpp_ssl_context.h>

#include "tls_identity.h"
#include "transport/h3_ws_transport.h"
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
  std::size_t backlog = 0;
  /// Control bytes still queued right after the sends, before the loop turns.
  std::size_t control_backlog_while_stalled = 0;
  /// Live reading updated on the loop thread while the viewer drains.
  std::atomic<std::size_t> control_backlog_live{0};
};

/// Host side: an h3 WebSocket server on 127.0.0.1 whose accepted session is
/// wrapped by the real h3_ws_transport. The test drives the send plan in one
/// loop turn so no write can slip in between, the same way the session layer
/// calls the transport.
void run_server(std::string cert_path, std::string key_path,
                std::promise<int> port_promise, std::atomic<bool>& running,
                std::atomic<bool>& ready, std::atomic<bool>& run_actions,
                std::atomic<bool>& actions_done, actions& result) {
  uvcpp_loop loop;
  if (loop.init() != 0) {
    port_promise.set_value(-1);
    return;
  }
  uvcpp_ssl_context server_tls(tls_mode::SERVER);
  if (!server_tls.load_certificate_file(cert_path) ||
      !server_tls.load_private_key_file(key_path)) {
    port_promise.set_value(-1);
    loop.loop_close();
    return;
  }
  uvcpp_h3_ws_server server(&loop);
  server.set_ssl_context(&server_tls);
  if (server.bind("127.0.0.1", 0) != 0) {
    port_promise.set_value(-1);
    loop.loop_close();
    return;
  }
  std::shared_ptr<h3_ws_transport> transport;
  uvcpp_h3_ws_server::callbacks cbs;
  cbs.on_open = [&](uvcpp_h3_ws_connection& conn, const std::string&) {
    transport = std::make_shared<h3_ws_transport>("127.0.0.1");
    transport->attach(&conn);
    transport->set_handlers(
        [](const std::string&) {}, [](const uint8_t*, std::size_t) {},
        [](int, const std::string&) {});
    ready.store(true);
  };
  cbs.on_text = [&](uvcpp_h3_ws_connection&, const std::string& text) {
    if (transport) transport->deliver_text(text);
  };
  cbs.on_binary = [&](uvcpp_h3_ws_connection&, const uint8_t* data,
                      std::size_t len) {
    if (transport) transport->deliver_binary(data, len);
  };
  cbs.on_close = [&](uvcpp_h3_ws_connection&, ws_close_code code,
                     const std::string& reason) {
    if (transport) transport->link_closed(static_cast<int>(code), reason);
  };
  if (server.listen(cbs) != 0) {
    port_promise.set_value(-1);
    loop.loop_close();
    return;
  }
  port_promise.set_value(server.configured_port());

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
      result.backlog = transport->video_backlog_bytes();
      // No loop turn has run since these sends, so the control message has not
      // been written yet and must still be counted.
      result.control_backlog_while_stalled =
          transport->control_backlog_bytes();
      actions_done.store(true);
    }
    if (transport) {
      result.control_backlog_live.store(transport->control_backlog_bytes());
    }
    loop.run(UV_RUN_NOWAIT);
    std::this_thread::sleep_for(std::chrono::milliseconds(1));
  }
  if (transport) transport->close(transport_close::normal, "test done");
  server.stop();
  loop.loop_close();
}

/// Viewer side: connects the HTTP/3 WebSocket. While @p paused the loop does
/// not run, so nothing drains the QUIC stream or acknowledges packets and the
/// host-side writer has to hold its backlog.
void run_client(int port, std::atomic<bool>& paused, std::atomic<bool>& stop,
                std::atomic<bool>& connected, sink& seen) {
  uvcpp_loop loop;
  if (loop.init() != 0) return;
  auto tls = std::make_shared<uvcpp_ssl_context>(tls_mode::CLIENT);
  tls->set_verify_mode(tls_verify_mode::NONE);
  tls->set_alpn_protos({"h3"});
  auto quic = std::make_shared<uvcpp_quic_client>(&loop);
  quic->set_ssl_context(tls.get());
  quic->set_alpn_protos({"h3"});
  std::unique_ptr<uvcpp_h3_connection> h3;
  std::unique_ptr<uvcpp_h3_ws_connection> ws;
  const int rc = quic->connect(
      "127.0.0.1", port, [&](int status) {
        if (status != 0) return;
        uvcpp_quic_connection* connection =
            quic ? quic->connection() : nullptr;
        if (connection == nullptr) return;
        h3 = std::make_unique<uvcpp_h3_connection>(connection, false);
        uvcpp_h3_connection::callbacks h3cbs;
        h3cbs.on_disconnect = [](uvcpp_h3_connection&) {};
        if (h3->start(h3cbs) != 0) {
          h3.reset();
          return;
        }
        uvcpp_h3_ws_connection::callbacks wc;
        wc.on_text = [&seen](const std::string&) {
          std::lock_guard<std::mutex> lock(seen.mutex);
          ++seen.text;
        };
        wc.on_binary = [&seen](const uint8_t*, std::size_t len) {
          std::lock_guard<std::mutex> lock(seen.mutex);
          ++seen.binary;
          seen.binary_bytes += len;
        };
        ws = uvcpp_h3_ws_connection::connect(*h3, "/ws/session", "127.0.0.1",
                                             wc);
        if (ws != nullptr) connected.store(true);
      });
  if (rc != 0) {
    loop.loop_close();
    return;
  }
  while (!stop.load()) {
    if (paused.load()) {
      std::this_thread::sleep_for(std::chrono::milliseconds(1));
      continue;
    }
    loop.run(UV_RUN_NOWAIT);
    std::this_thread::sleep_for(std::chrono::milliseconds(1));
  }
  if (ws) ws->close();
  ws.reset();
  h3.reset();
  quic->close();
  loop.loop_close();
}

}  // namespace

int main() {
  if (!exposes_pending_send_bytes<uvcpp::uvcpp_h3_ws_connection>::value) {
    std::printf(
        "SKIP: this libuvcpp has no h3 ws pending_send_bytes() probe\n");
    return 77;
  }

  const std::string dir = "/tmp/molink-h3-ws-backlog";
  std::error_code ignored;
  std::filesystem::create_directories(dir, ignored);
  const molink::tls_identity identity =
      molink::load_or_create_tls_identity(dir, "molink-h3-ws-backlog");
  if (!identity.ok()) {
    std::printf("SKIP: no TLS identity: %s\n", identity.error.c_str());
    return 77;
  }

  std::atomic<bool> running{true};
  std::atomic<bool> paused{false};
  std::atomic<bool> stop{false};
  std::atomic<bool> server_ready{false};
  std::atomic<bool> client_connected{false};
  std::atomic<bool> run_actions{false};
  std::atomic<bool> actions_done{false};
  sink seen;
  actions result;
  std::promise<int> port_promise;
  std::future<int> port_future = port_promise.get_future();
  std::thread server_thread([&] {
    run_server(identity.cert_path, identity.key_path,
               std::move(port_promise), running, server_ready, run_actions,
               actions_done, result);
  });
  const int port = port_future.get();
  if (port < 0) {
    std::printf("SKIP: the h3 websocket endpoint did not come up\n");
    running = false;
    server_thread.join();
    return 77;
  }
  std::thread client_thread([&] {
    run_client(port, paused, stop, client_connected, seen);
  });

  const auto connected_deadline =
      std::chrono::steady_clock::now() + std::chrono::seconds(20);
  while ((!server_ready.load() || !client_connected.load()) &&
         std::chrono::steady_clock::now() < connected_deadline) {
    std::this_thread::sleep_for(std::chrono::milliseconds(2));
  }
  expect(server_ready.load() && client_connected.load(),
         "the h3 websocket pair completes the handshake");

  if (server_ready.load() && client_connected.load()) {
    // Stall the viewer: it stops running its loop, so nothing drains the QUIC
    // stream while the host writes.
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

    std::printf("h3 ws backlog: video %d frames, drops %llu, queued %zu B\n",
                result.video_accepted,
                static_cast<unsigned long long>(result.drops), result.backlog);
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
    expect(result.backlog > 0,
           "the stalled viewer leaves the accepted bytes queued on the writer");
    std::printf("h3 ws backlog: control %zu B queued while the viewer is "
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
    std::printf("h3 ws backlog: control backlog %zu B after drain\n",
                backlog_after_drain);
    expect(backlog_after_drain == 0,
           "the control backlog clears once the control message is written");
  }

  stop.store(true);
  paused.store(false);
  client_thread.join();
  running.store(false);
  server_thread.join();
  std::printf("h3 ws transport backlog: %d failure(s)\n", g_failures);
  return g_failures == 0 ? 0 : 1;
}

#else  // !(MOLINK_HAVE_H3_WS && UVCPP_HTTP3_ENABLE && UVCPP_QUIC_ENABLE)

int main() {
  std::printf("SKIP: libuvcpp was built without HTTP/3 WebSocket support\n");
  return 77;
}

#endif
