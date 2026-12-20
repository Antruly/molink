// The ICE (P2P) session transport hands every datagram straight to the socket
// queue, so a slow peer let video frames grow that queue without limit and no
// drop was ever reported. It now shares the channel split of the other
// datagram/stream writers: video fills its share of the 8 MiB window, one
// 256 KiB file chunk and control/audio still fit beside saturated video, and a
// refused video frame is counted as a drop without closing the link.
//
// The test drives two real libjuice agents over the host's IPv4 addresses,
// wraps the sender in a juice_transport, stops the event loop while the socket
// send queue fills, then resumes it and checks that the queue drains and a
// control text crosses the pair afterwards.
#include <uvcpp/uvcpp_config.h>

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

#include "p2p/ice_agent.h"
#include "platform/net_addresses.h"
#include "transport/juice_transport.h"
#include "transport/relay_write_budget.h"

namespace {

int g_failures = 0;
int g_skips = 0;

void expect(bool ok, const char* what) {
  if (ok) return;
  ++g_failures;
  std::fprintf(stderr, "FAIL: %s\n", what);
}

void skip(const char* what) {
  ++g_skips;
  std::printf("SKIP: %s\n", what);
}

bool wait_state(uvcpp::uvcpp_loop* loop, molink::ice_agent& agent, int want,
                int budget_ms) {
  const auto deadline = std::chrono::steady_clock::now() +
                        std::chrono::milliseconds(budget_ms);
  while (std::chrono::steady_clock::now() < deadline) {
    if (agent.state() == want) return true;
    loop->run(UV_RUN_ONCE);
  }
  return agent.state() == want;
}

constexpr std::size_t kVideoFrame = 512u * 1024u;
constexpr std::size_t kFileChunk = 256u * 1024u;
constexpr const char kControlText[] = "{\"type\":\"ice-probe-ping\"}";

}  // namespace

int main() {
  uvcpp::uvcpp_loop loop;
  if (loop.init() != 0) {
    std::fprintf(stderr, "FAIL: cannot create the event loop\n");
    return 1;
  }

  if (molink::platform::local_ipv4_addresses().empty()) {
    skip("ICE pair needs a non-loopback IPv4 address");
    loop.loop_close();
    std::printf("juice transport backlog: 0 failure(s), 1 skip(s)\n");
    return 77;
  }

  auto sender = std::make_shared<molink::ice_agent>(&loop);
  molink::ice_agent receiver(&loop);
  std::string error;
  if (!sender->start(std::string(), 0, error, molink::ice_family::ipv4) ||
      !receiver.start(std::string(), 0, error, molink::ice_family::ipv4)) {
    std::fprintf(stderr, "FAIL: ICE start failed: %s\n", error.c_str());
    loop.loop_close();
    return 1;
  }

  bool drained_control_seen = false;
  std::string drained_control_payload;
  std::size_t received_datagrams = 0;
  receiver.set_data_handler(
      [&](const std::uint8_t* data, std::size_t len) {
        ++received_datagrams;
        if (len > 0 && data[0] == 0x00) {
          const std::string text(reinterpret_cast<const char*>(data + 1),
                                 len - 1);
          if (text.find("ice-probe-after-drain") != std::string::npos) {
            drained_control_seen = true;
            drained_control_payload = text;
          }
        }
      });

  const std::string desc_sender = sender->local_description();
  const std::string desc_receiver = receiver.local_description();
  if (desc_sender.empty() || desc_receiver.empty() ||
      !sender->apply_remote_offer(desc_receiver, {}) ||
      !receiver.apply_remote_offer(desc_sender, {})) {
    std::fprintf(stderr, "FAIL: ICE description exchange failed\n");
    loop.loop_close();
    return 1;
  }
  const bool connected =
      wait_state(&loop, *sender, JUICE_STATE_COMPLETED, 8000) &&
      wait_state(&loop, receiver, JUICE_STATE_COMPLETED, 8000);
  expect(connected, "the ICE pair connects over host candidates");
  if (!connected) {
    loop.loop_close();
    std::printf("juice transport backlog: %d failure(s)\n", g_failures);
    return 1;
  }

  auto transport = std::make_shared<molink::juice_transport>(
      sender, "127.0.0.1", 0);
  bool closed = false;
  std::string close_reason;
  transport->set_handlers(
      [](const std::string&) {}, [](const std::uint8_t*, std::size_t) {},
      [&](int, const std::string& reason) {
        closed = true;
        close_reason = reason;
      });

  // Stop running the loop so the socket send queue holds the frames instead of
  // draining to the peer; this is the slow-link case the window bounds.
  const std::vector<std::uint8_t> video(kVideoFrame, 0x5a);
  const std::vector<std::uint8_t> file(kFileChunk, 0x33);
  const std::vector<std::uint8_t> audio(256, 0x44);

  int frames = 0;
  while (frames < 64 &&
         transport->send_binary(molink::transport_channel::video,
                                video.data(), video.size())) {
    ++frames;
  }
  expect(frames >= 8, "video fills its share of the ICE send window");
  expect(transport->video_backlog_bytes() > 6u * 1024u * 1024u,
         "the video frames wait in the socket send queue");
  const std::uint64_t drops = transport->take_video_drops();
  expect(drops >= 1, "the refused video frame is counted as a drop");
  expect(transport->take_video_drops() == 0,
         "take_video_drops resets the counter");
  expect(!closed, "refusing video never tears the ICE link down");

  int file_chunks = 0;
  while (file_chunks < 8 &&
         transport->send_binary(molink::transport_channel::file,
                                file.data(), file.size())) {
    ++file_chunks;
  }
  expect(file_chunks >= 1,
         "a 256 KiB file chunk fits beside saturated video");
  expect(file_chunks < 8,
         "file chunks are refused once the window is full");
  expect(transport->take_video_drops() == 0,
         "a refused file chunk is not counted as a video drop");
  expect(transport->control_backlog_bytes() == 0,
         "video and file datagrams queue without counting as control backlog");
  expect(transport->send_text(molink::transport_channel::control,
                              kControlText),
         "control still fits in its reserve");
  const std::size_t control_datagram = std::strlen(kControlText) + 1;
  expect(transport->control_backlog_bytes() == control_datagram,
         "the control backlog reports the queued control datagram");
  expect(transport->send_binary(molink::transport_channel::audio,
                                audio.data(), audio.size()),
         "audio still fits in its reserve");
  expect(transport->control_backlog_bytes() == control_datagram,
         "an audio datagram does not change the control backlog");
  expect(!closed, "the queue limits leave the ICE link open");

  std::printf(
      "ice send backlog: video %d frames, file %d chunks, drops %llu, "
      "queued %zu B\n",
      frames, file_chunks, static_cast<unsigned long long>(drops),
      transport->video_backlog_bytes());

  // Resume the loop: the queued datagrams drain, the link stays up, and a new
  // control text crosses the pair afterwards.
  const auto drain_deadline =
      std::chrono::steady_clock::now() + std::chrono::seconds(5);
  while (transport->video_backlog_bytes() > 256u * 1024u &&
         std::chrono::steady_clock::now() < drain_deadline) {
    loop.run(UV_RUN_NOWAIT);
    std::this_thread::sleep_for(std::chrono::milliseconds(1));
  }
  expect(transport->video_backlog_bytes() <= 256u * 1024u,
         "the ICE socket queue drains once the loop resumes");
  expect(transport->control_backlog_bytes() == 0,
         "the control backlog clears once the control datagram is written");
  expect(!closed, "draining the queue leaves the ICE link open");

  const std::string after_drain = "{\"type\":\"ice-probe-after-drain\"}";
  expect(transport->send_text(molink::transport_channel::control,
                              after_drain),
         "control can be sent again after the queue drains");
  const auto receive_deadline =
      std::chrono::steady_clock::now() + std::chrono::seconds(3);
  while (!drained_control_seen &&
         std::chrono::steady_clock::now() < receive_deadline) {
    loop.run(UV_RUN_NOWAIT);
    std::this_thread::sleep_for(std::chrono::milliseconds(1));
  }
  expect(drained_control_seen,
         "the control text crosses the ICE pair after draining");
  if (drained_control_seen) {
    expect(drained_control_payload.find("ice-probe-after-drain") !=
               std::string::npos,
           "the received control text is the one that was sent");
  }
  std::printf("ice send backlog: control after drain received over %zu datagrams\n",
              received_datagrams);

  if (closed && !close_reason.empty()) {
    std::fprintf(stderr, "ice transport closed early: %s\n",
                 close_reason.c_str());
  }
  transport->close(1000, "done");
  loop.loop_close();
  std::printf("juice transport backlog: %d failure(s), %d skip(s)\n",
              g_failures, g_skips);
  return g_failures == 0 ? 0 : 1;
}
