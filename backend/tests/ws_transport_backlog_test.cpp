// The direct WebSocket writer (`ws_transport`, the /ws/session path) used to
// gate only video: file chunks and control messages went into libuvcpp's
// write queue without any limit while a viewer stopped reading. This test runs
// the real ws_transport over a loopback WebSocket pair whose client stops
// pumping its event loop after the handshake, and checks the channel split:
//
//   * video frames fill only their 256 KiB share; the frame that crosses it is
//     refused and counted as a drop without closing the link;
//   * one whole 256 KiB file chunk still fits beside saturated video, and the
//     second file chunk is refused (the pull loop retries the same offset);
//   * a control text message and an audio packet still fit in the reserve;
//   * every accepted message arrives once the client starts reading again.

#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <future>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include <uvcpp/uvcpp_config.h>

#include "protocol/frame_packet.h"
#include "transport/relay_write_budget.h"
#include "transport/ws_transport.h"

#if UVCPP_WEB_ENABLE && UVCPP_WEB_WS_ENABLE
#include <web/uvcpp_ws_client.h>
#include <web/uvcpp_ws_server.h>
#endif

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

constexpr std::size_t kVideoFrame = 63u * 1024u;
constexpr std::size_t kFileChunk = 256u * 1024u;
constexpr std::size_t kVideoShare =
    kRelayWebSocketWindowBytes - kRelayWebSocketReserveBytes -
    kRelayWebSocketFileShareBytes;

/// Deterministic, incompressible-looking filler: uvcpp negotiates
/// permessage-deflate by default, and a repeated byte would compress to a few
/// bytes and never apply any queue pressure.
void fill_payload(uint8_t* out, std::size_t len, uint32_t seed) {
  uint64_t state = 0x9e3779b97f4a7c15ull ^ (static_cast<uint64_t>(seed) << 32);
  for (std::size_t i = 0; i < len; ++i) {
    state ^= state << 13;
    state ^= state >> 7;
    state ^= state << 17;
    out[i] = static_cast<uint8_t>(state >> 24);
  }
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

#if UVCPP_WEB_ENABLE && UVCPP_WEB_WS_ENABLE

struct sink {
  std::mutex mutex;
  int text = 0;
  int binary = 0;
  std::size_t binary_bytes = 0;
};

struct actions {
  std::size_t video_accepted = 0;
  std::size_t video_bytes = 0;
  bool video_refused = false;
  bool file_first = false;
  bool file_second = false;
  bool control_text = false;
  bool audio = false;
  /// Untyped (legacy) sends on the saturated window: both must be refused on
  /// the channel their MOLK header names, not queued without a limit.
  bool legacy_video = true;
  bool legacy_file = true;
  uint64_t legacy_drops = 0;
  uint64_t drops = 0;
  /// Control bytes still queued right after the sends, before the loop turns.
  std::size_t control_backlog_while_stalled = 0;
  /// Control bytes still queued once the viewer drained everything.
  std::size_t control_backlog_after_drain = 0;
};

constexpr const char* kPingText = "{\"type\":\"ping\"}";

/// Client side: connect, then stop running the loop while @p paused so the
/// socket stops draining. The loop runs again when the test resumes.
void run_client(int port, std::atomic<bool>& paused, std::atomic<bool>& stop,
                std::atomic<bool>& connected, sink& seen) {
  uvcpp::uvcpp_ws_client client;
  client.on_text([&seen](const std::string&) {
    std::lock_guard<std::mutex> lock(seen.mutex);
    ++seen.text;
  });
  client.on_binary([&seen](const uint8_t*, std::size_t len) {
    std::lock_guard<std::mutex> lock(seen.mutex);
    ++seen.binary;
    seen.binary_bytes += len;
  });
  const std::string url =
      "ws://127.0.0.1:" + std::to_string(port) + "/ws/session";
  client.connect(url, [&connected](uvcpp::uvcpp_ws_connection* conn, int err) {
    if (err == 0 && conn != nullptr) connected.store(true);
  });
  while (!stop.load()) {
    if (paused.load()) {
      std::this_thread::sleep_for(std::chrono::milliseconds(1));
      continue;
    }
    client.run(UV_RUN_NOWAIT);
    std::this_thread::sleep_for(std::chrono::milliseconds(1));
  }
  client.close();
}

/// Server side: owns the loop that ws_transport sends on (the same thread
/// rule the real /ws/session handler follows). Once the transport exists the
/// test drives the sends in one loop turn so no write can run in between.
void run_server(std::promise<int> port_promise, std::atomic<bool>& running,
                std::atomic<bool>& connected, std::atomic<bool>& run_actions,
                std::atomic<bool>& actions_done, std::atomic<bool>& paused,
                std::atomic<bool>& check_drained,
                std::atomic<bool>& drained_checked, actions& result) {
  uvcpp::uvcpp_ws_server server;
  int bound = -1;
  for (int candidate = 39300; candidate < 39400; ++candidate) {
    if (server.bind("127.0.0.1", candidate) == 0) {
      bound = candidate;
      break;
    }
  }
  if (bound < 0 || server.listen() != 0) {
    port_promise.set_value(-1);
    return;
  }
  std::shared_ptr<ws_transport> transport;
  server.on_connection([&](uvcpp::uvcpp_ws_connection* conn) {
    transport = std::make_shared<ws_transport>(conn, "127.0.0.1", bound);
    transport->set_handlers(
        [](const std::string&) {}, [](const uint8_t*, std::size_t) {},
        [](int, const std::string&) {});
    connected.store(true);
  });
  port_promise.set_value(bound);

  while (running.load()) {
    if (run_actions.load() && transport) {
      run_actions.store(false);
      const std::vector<uint8_t> video =
          make_packet(protocol::packet_type::frame, kVideoFrame, 1);
      for (int i = 0; i < 64; ++i) {
        if (!transport->send_binary(transport_channel::video, video.data(),
                                    video.size())) {
          result.video_refused = true;
          break;
        }
        ++result.video_accepted;
        result.video_bytes += video.size();
      }
      const std::vector<uint8_t> file =
          make_packet(protocol::packet_type::file_data, kFileChunk, 2);
      result.file_first = transport->send_binary(
          transport_channel::file, file.data(), file.size());
      result.file_second = transport->send_binary(
          transport_channel::file, file.data(), file.size());
      result.control_text = transport->send_text(
          transport_channel::control, kPingText);
      const std::vector<uint8_t> audio =
          make_packet(protocol::packet_type::audio, 128, 3);
      result.audio = transport->send_binary(
          transport_channel::audio, audio.data(), audio.size());
      result.drops = transport->take_video_drops();
      // The browser proxy still uses the untyped API. With the window full of
      // the real shares, a video packet sent that way has to hit the video
      // share (refused and counted as a drop) and a file packet the bulk
      // limit, instead of sneaking into the socket queue unbounded.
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
    if (check_drained.exchange(false) && transport) {
      result.control_backlog_after_drain = transport->control_backlog_bytes();
      drained_checked.store(true);
    }
    server.run(UV_RUN_NOWAIT);
    std::this_thread::sleep_for(std::chrono::milliseconds(1));
  }
  if (transport) transport->close(transport_close::normal, "test done");
  server.stop();
}

#endif

}  // namespace

int main() {
#if !(UVCPP_WEB_ENABLE && UVCPP_WEB_WS_ENABLE)
  std::printf("SKIP: libuvcpp was built without WEB or WEB WS\n");
  return 77;
#else
  std::atomic<bool> running{true};
  std::atomic<bool> paused{false};
  std::atomic<bool> client_stop{false};
  std::atomic<bool> server_connected{false};
  std::atomic<bool> client_connected{false};
  std::atomic<bool> run_actions{false};
  std::atomic<bool> actions_done{false};
  std::atomic<bool> check_drained{false};
  std::atomic<bool> drained_checked{false};
  sink seen;
  actions result;
  std::promise<int> port_promise;
  std::future<int> port_future = port_promise.get_future();
  std::thread server_thread([&] {
    run_server(std::move(port_promise), running, server_connected,
               run_actions, actions_done, paused, check_drained,
               drained_checked, result);
  });
  const int port = port_future.get();
  if (port < 0) {
    std::printf("SKIP: no free loopback port for the viewer\n");
    running = false;
    server_thread.join();
    return 77;
  }
  std::thread client_thread([&] {
    run_client(port, paused, client_stop, client_connected, seen);
  });

  const auto connected_deadline =
      std::chrono::steady_clock::now() + std::chrono::seconds(10);
  while ((!server_connected.load() || !client_connected.load()) &&
         std::chrono::steady_clock::now() < connected_deadline) {
    std::this_thread::sleep_for(std::chrono::milliseconds(2));
  }
  expect(server_connected.load() && client_connected.load(),
         "the websocket pair completes the handshake");

  if (server_connected.load() && client_connected.load()) {
    // Stall the viewer: it stops running its loop, so nothing drains the
    // socket while the host writes.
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

    std::printf("ws backlog: video %zu frames (%zu B), drops %llu\n",
                result.video_accepted, result.video_bytes,
                static_cast<unsigned long long>(result.drops));
    expect(result.video_accepted * kVideoFrame <= kVideoShare,
           "video fills only its share of the websocket window");
    expect(result.video_refused,
           "the frame that crosses the video share is refused");
    expect(result.video_bytes == result.video_accepted * kVideoFrame,
           "accepted video accounts for every queued frame");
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
    expect(!result.file_second && result.control_text,
           "refusing a file chunk leaves the link open for control");
    std::printf("ws backlog: control %zu B queued while the viewer is stalled\n",
                result.control_backlog_while_stalled);
    expect(result.control_backlog_while_stalled == std::strlen(kPingText),
           "the control backlog counts the control message until its write "
           "completes");

    // Resume the viewer: everything accepted has to arrive.
    paused.store(false);
    const auto drain_deadline =
        std::chrono::steady_clock::now() + std::chrono::seconds(15);
    int got_text = 0;
    int got_binary = 0;
    std::size_t got_bytes = 0;
    for (;;) {
      {
        std::lock_guard<std::mutex> lock(seen.mutex);
        got_text = seen.text;
        got_binary = seen.binary;
        got_bytes = seen.binary_bytes;
      }
      if (got_binary >= static_cast<int>(result.video_accepted) + 2 &&
          got_text >= 1) {
        break;
      }
      if (std::chrono::steady_clock::now() >= drain_deadline) break;
      std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }
    expect(got_text == 1, "the accepted control message is delivered once");
    expect(got_binary == static_cast<int>(result.video_accepted) + 2,
           "every accepted video, file and audio message arrives once");
    expect(got_bytes > 0, "the delivered messages carry their payload bytes");

    // Once the viewer reads again the write completes and the counter clears.
    check_drained.store(true);
    const auto drained_deadline =
        std::chrono::steady_clock::now() + std::chrono::seconds(5);
    while (!drained_checked.load() &&
           std::chrono::steady_clock::now() < drained_deadline) {
      std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }
    expect(drained_checked.load(),
           "the transport reports the drained control backlog");
    std::printf("ws backlog: control backlog %zu B after drain\n",
                result.control_backlog_after_drain);
    expect(result.control_backlog_after_drain == 0,
           "the control backlog clears once the control message is written");
  }

  client_stop.store(true);
  paused.store(false);
  client_thread.join();
  running.store(false);
  server_thread.join();
  std::printf("ws transport backlog: %d failure(s)\n", g_failures);
  return g_failures == 0 ? 0 : 1;
#endif
}
