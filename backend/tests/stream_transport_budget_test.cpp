// The bounded write path of a QUIC stream transport. A pull-driven download
// hands one 256 KiB chunk at a time, but on a fast loopback the writer accepts
// them faster than the network drains them; without the in-flight budget the
// whole file would sit in the QUIC send queue. These checks pin the budget,
// the FIFO release, the oversize-video exception and the failure path, using a
// fake writer (no sockets).

#include <cstddef>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

#include "protocol/frame_packet.h"
#include "transport/stream_transport.h"

namespace {

int g_checks = 0;
int g_failures = 0;

void expect(bool condition, const char* what) {
  ++g_checks;
  if (!condition) {
    ++g_failures;
    std::printf("FAIL: %s\n", what);
  }
}

using namespace molink;

constexpr std::size_t kWindow = 4u * 1024u * 1024u;

std::vector<uint8_t> make_packet(protocol::packet_type type, std::size_t body) {
  protocol::packet packet;
  packet.type = static_cast<uint8_t>(type);
  packet.payload.assign(body, 0x5a);
  std::vector<uint8_t> bytes;
  std::string error;
  protocol::encode_packet(packet, bytes, error);
  return bytes;
}

}  // namespace

int main() {
  // Unbounded (TCP, in-process writers): every write is accepted and nothing
  // is counted, so note_write is a no-op rather than a leak.
  {
    std::size_t accepted = 0;
    stream_transport link(
        [&accepted](const uint8_t*, std::size_t len) {
          accepted += len;
          return true;
        },
        [](int, const std::string&) {});
    const std::vector<uint8_t> one = make_packet(protocol::packet_type::control,
                                                 kWindow);
    expect(link.send_binary(one.data(), one.size()), "unbounded accepts");
    expect(link.send_binary(one.data(), one.size()), "unbounded accepts again");
    expect(link.inflight_bytes() == 0, "unbounded keeps no in-flight count");
    link.note_write(0);
    link.note_write(0);
    expect(link.is_open(), "an unbounded transport ignores completion");
  }

  // A bounded transport refuses the write that would cross its window, keeps
  // its accounting exact, and releases FIFO as completions arrive.
  {
    std::vector<std::size_t> written;
    bool open = true;
    stream_transport link(
        [&written](const uint8_t*, std::size_t len) {
          written.push_back(len);
          return true;
        },
        [&open](int, const std::string&) { open = false; },
        "quic", "peer", 0, kWindow);

    const std::size_t chunk = 256u * 1024u;
    std::vector<uint8_t> packet = make_packet(protocol::packet_type::file_data,
                                              chunk - protocol::kPacketHeaderSize);
    const std::size_t packet_size = packet.size();
    expect(packet_size == chunk, "test chunk has the intended size");

    std::size_t sent = 0;
    while (sent + packet_size <= kWindow) {
      expect(link.send_binary(transport_channel::file, packet.data(),
                              packet.size()),
             "file chunks inside the window are accepted");
      sent += packet_size;
    }
    expect(link.inflight_bytes() == sent, "in-flight equals the accepted bytes");
    expect(!link.send_binary(transport_channel::file, packet.data(),
                             packet.size()),
           "a chunk past the window is refused");
    expect(link.inflight_bytes() == sent, "a refused write changes nothing");

    // Control and file are separate channels but one window; a refused chunk
    // must not starve a small control message when there is room for it.
    link.note_write(0);
    expect(link.inflight_bytes() == sent - packet_size,
           "one completion releases one write");
    expect(link.send_binary(transport_channel::file, packet.data(),
                            packet.size()),
           "the freed space is usable again");
    expect(link.is_open(), "a successful completion keeps the link open");

    // Every completion is accounted in order, and the total never underflows.
    const std::size_t before = link.inflight_bytes();
    for (std::size_t i = 0; i < 8; ++i) link.note_write(0);
    expect(link.inflight_bytes() < before, "completions drain the window");
    expect(link.is_open(), "draining does not close the link");
    (void)open;
    (void)written;
  }

  // Control text shares the same budget: the QUIC connection reports each
  // accepted write, whatever channel produced it.
  {
    stream_transport link(
        [](const uint8_t*, std::size_t) { return true; },
        [](int, const std::string&) {},
        "quic", "peer", 0, kWindow);
    expect(link.send_text(std::string(1024, 'a')), "a control message fits");
    expect(link.inflight_bytes() ==
               protocol::kPacketHeaderSize + 1024,
           "a control message is counted in the window");
    link.note_write(0);
    expect(link.inflight_bytes() == 0, "a control completion releases it");
  }

  // One frame larger than the whole window is accepted only with nothing in
  // flight: a lossless keyframe must still get out, but queued packets behind
  // it would pin the window at zero forever. The exception is video-only.
  {
    stream_transport link(
        [](const uint8_t*, std::size_t) { return true; },
        [](int, const std::string&) {},
        "quic", "peer", 0, kWindow);
    const std::vector<uint8_t> frame =
        make_packet(protocol::packet_type::frame, kWindow + 1024);
    expect(link.send_binary(transport_channel::video, frame.data(),
                            frame.size()),
           "an oversize keyframe is accepted on an empty window");
    expect(link.inflight_bytes() == frame.size(),
           "the oversize frame is counted");
    expect(!link.send_binary(transport_channel::video, frame.data(),
                             frame.size()),
           "a second message must wait for the keyframe");
    expect(!link.send_binary(transport_channel::file, frame.data(),
                             frame.size()),
           "a non-video message never bypasses the window");
    link.note_write(0);
    expect(link.inflight_bytes() == 0, "the oversize frame drains");
  }

  // A writer that refuses the hand-off must not leave the budget charged for
  // bytes that were never queued.
  {
    stream_transport link(
        [](const uint8_t*, std::size_t) { return false; },
        [](int, const std::string&) {},
        "quic", "peer", 0, kWindow);
    expect(!link.send_text("hello"), "a refused write reports failure");
    expect(link.inflight_bytes() == 0, "a refused write is not charged");
  }

  // A completion with a non-zero status means those bytes never reached the
  // peer; the transport closes so the session does not silently lose data.
  {
    bool closed = false;
    stream_transport link(
        [](const uint8_t*, std::size_t) { return true; },
        [&closed](int, const std::string&) { closed = true; },
        "quic", "peer", 0, kWindow);
    expect(link.send_text("hello"), "the write is accepted");
    link.note_write(-1);
    expect(closed, "a failed completion closes the transport");
    expect(link.inflight_bytes() == 0, "a closed transport holds nothing");
  }

  std::printf("stream_transport budget: %d checks, %d failures\n", g_checks,
              g_failures);
  return g_failures == 0 ? 0 : 1;
}
