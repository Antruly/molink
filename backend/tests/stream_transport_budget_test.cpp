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
// What the transport keeps free inside a bounded window: control/audio keep
// their reserve and video leaves the file share alone. The constants are read
// from the class so the test cannot drift from the implementation.
constexpr std::size_t kControlReserve = stream_transport::kControlReserveBytes;
constexpr std::size_t kFileShare = stream_transport::kFileShareBytes;
constexpr std::size_t kFileLimit = kWindow - kControlReserve;
constexpr std::size_t kVideoLimit = kWindow - kControlReserve - kFileShare;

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
    expect(link.video_backlog_bytes() == 0,
           "an unbounded transport reports no video backlog");
    expect(link.control_backlog_bytes() == 0,
           "an unbounded transport holds no control backlog");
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
    while (sent + packet_size <= kFileLimit) {
      expect(link.send_binary(transport_channel::file, packet.data(),
                              packet.size()),
             "file chunks inside the file limit are accepted");
      sent += packet_size;
    }
    expect(link.inflight_bytes() == sent, "in-flight equals the accepted bytes");
    expect(!link.send_binary(transport_channel::file, packet.data(),
                             packet.size()),
           "a chunk past the file limit is refused");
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

  // Video saturating the link cannot spend the whole window: it stops at its
  // slice, so a whole 256 KiB file chunk still fits (the file share) and a
  // control message still fits (the control reserve).
  {
    stream_transport link(
        [](const uint8_t*, std::size_t) { return true; },
        [](int, const std::string&) {},
        "quic", "peer", 0, kWindow);
    const std::size_t frame = 64u * 1024u;
    const std::vector<uint8_t> picture = make_packet(
        protocol::packet_type::frame, frame - protocol::kPacketHeaderSize);
    expect(picture.size() == frame, "test frame has the intended size");
    std::size_t frames = 0;
    while (link.send_binary(transport_channel::video, picture.data(),
                            picture.size())) {
      frames += 1;
    }
    expect(frames * frame == kVideoLimit,
           "video stops at its slice, leaving the file share in reach");
    expect(link.inflight_bytes() == kVideoLimit,
           "the video slice is what sits in flight");
    // The host reads this figure for the stats panel and for the tile cadence
    // throttle; it used to fall back to the base class's constant zero on
    // QUIC direct sessions even while a slice full of video was queued.
    expect(link.video_backlog_bytes() == kVideoLimit,
           "the video backlog reports the bytes waiting in the window");
    expect(link.video_backlog_bytes() > 512u * 1024u,
           "a saturated QUIC window crosses the tile pressure threshold");

    const std::size_t chunk = 256u * 1024u;
    const std::vector<uint8_t> file_chunk = make_packet(
        protocol::packet_type::file_data, chunk - protocol::kPacketHeaderSize);
    expect(link.send_binary(transport_channel::file, file_chunk.data(),
                            file_chunk.size()),
           "a full file chunk fits while video is saturated");
    expect(link.inflight_bytes() == kVideoLimit + chunk,
           "the file chunk is counted in the window");
    expect(!link.send_binary(transport_channel::file, file_chunk.data(),
                             file_chunk.size()),
           "the file channel stops at the window minus the control reserve");
    expect(!link.send_binary(transport_channel::video, picture.data(),
                             picture.size()),
           "video waits once its slice is full");
    expect(link.send_text(std::string(48u * 1024u, 'c')),
           "a control message still fits in the control reserve");

    // Drain everything: the video slice is usable again from empty.
    for (std::size_t i = 0; i < frames + 2; ++i) link.note_write(0);
    expect(link.inflight_bytes() == 0, "the window drains completely");
    expect(link.video_backlog_bytes() == 0,
           "a drained window reports no video backlog");
    expect(link.send_binary(transport_channel::video, picture.data(),
                            picture.size()),
           "video sends again once the window is empty");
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

  // Control traffic is a reliable stream: terminal output, clipboard sync and
  // open/exit notices ride it, and a viewer renders a hole where a dropped
  // byte was. A full window must therefore hold a control packet and write it,
  // in order, once completions free space; reporting "refused" to the caller
  // loses those bytes for good.
  {
    std::vector<std::string> writes;
    stream_transport link(
        [&writes](const uint8_t* data, std::size_t len) {
          writes.emplace_back(reinterpret_cast<const char*>(data), len);
          return true;
        },
        [](int, const std::string&) {}, "quic", "peer", 0, kWindow);

    const std::size_t chunk = 256u * 1024u;
    const std::vector<uint8_t> filler = make_packet(
        protocol::packet_type::file_data, chunk - protocol::kPacketHeaderSize);
    std::size_t filled = 0;
    while (filled + filler.size() <= kFileLimit) {
      expect(link.send_binary(transport_channel::file, filler.data(),
                              filler.size()),
             "filler occupies the file limit");
      filled += filler.size();
    }
    // The control reserve is still free; one control message spends it so the
    // window is truly full before the held messages are sent.
    const std::string topup(
        kWindow - filled - protocol::kPacketHeaderSize - 64, 't');
    expect(link.send_text(topup), "a control message tops up the window");
    const std::size_t filled_all = link.inflight_bytes();
    expect(filled_all <= kWindow && kWindow - filled_all < 128,
           "the window is full to within a few bytes");
    const std::size_t written_before = writes.size();
    const std::string first(900, '1');
    const std::string second(700, '2');
    expect(link.send_text(first),
           "a control message on a full window is held, not refused");
    expect(link.send_text(second), "a second control message is held as well");
    expect(writes.size() == written_before,
           "no control bytes are written while the window is full");
    expect(link.inflight_bytes() == filled_all,
           "held control bytes do not charge the window");

    link.note_write(0);
    const std::size_t held = 2 * protocol::kPacketHeaderSize + first.size() +
                             second.size();
    expect(link.inflight_bytes() == filled_all - chunk + held,
           "one completion frees a chunk and the held messages take it");
    expect(writes.size() == written_before + 2,
           "both held messages leave once there is room");
    const auto payload = [](const std::string& packet) {
      return packet.substr(protocol::kPacketHeaderSize);
    };
    expect(writes.size() >= written_before + 2 &&
               payload(writes[writes.size() - 2]) == first &&
               payload(writes.back()) == second,
           "held control messages keep their order");
  }

  // The writer can also refuse the hand-off while the queue drains. The held
  // packet must stay ahead of newer traffic instead of being reordered.
  {
    std::vector<std::string> writes;
    bool accept = true;
    stream_transport link(
        [&writes, &accept](const uint8_t* data, std::size_t len) {
          if (!accept) return false;
          writes.emplace_back(reinterpret_cast<const char*>(data), len);
          return true;
        },
        [](int, const std::string&) {}, "quic", "peer", 0, kWindow);

    const std::size_t chunk = 256u * 1024u;
    const std::vector<uint8_t> filler = make_packet(
        protocol::packet_type::file_data, chunk - protocol::kPacketHeaderSize);
    while (link.inflight_bytes() + filler.size() <= kFileLimit) {
      expect(link.send_binary(transport_channel::file, filler.data(),
                              filler.size()),
             "filler occupies the file limit");
    }
    const std::size_t topup_len = kWindow - link.inflight_bytes() -
                                  protocol::kPacketHeaderSize - 64;
    expect(link.send_text(std::string(topup_len, 'z')),
           "a control message tops up the window");
    const std::string earlier(1200, 'a');
    expect(link.send_text(earlier), "the first control message is held");

    accept = false;
    const std::size_t before = writes.size();
    link.note_write(0);
    expect(writes.size() == before,
           "a writer refusal keeps the held packet queued");
    accept = true;

    const std::string later(600, 'b');
    expect(link.send_text(later),
           "traffic behind the queue is queued too, not jumped ahead");
    link.note_write(0);
    const auto payload = [](const std::string& packet) {
      return packet.substr(protocol::kPacketHeaderSize);
    };
    expect(writes.size() == before + 2 &&
               payload(writes[writes.size() - 2]) == earlier &&
               payload(writes.back()) == later,
           "the retried packet leaves before the newer one");
  }

  // A control packet larger than the whole window is a legal keyframe-sized
  // clipboard payload: it goes out when nothing else is in flight, and a held
  // one is written once the window drains completely.
  {
    std::vector<std::size_t> writes;
    stream_transport link(
        [&writes](const uint8_t* data, std::size_t len) {
          writes.push_back(len);
          return true;
        },
        [](int, const std::string&) {}, "quic", "peer", 0, kWindow);

    const std::vector<uint8_t> big =
        make_packet(protocol::packet_type::control, kWindow + 4096);
    expect(link.send_binary(transport_channel::control, big.data(),
                            big.size()),
           "an oversize control message is accepted on an empty window");
    expect(link.inflight_bytes() == big.size(),
           "the oversize control message is counted");
    link.note_write(0);
    expect(link.inflight_bytes() == 0, "the oversize control message drains");

    const std::size_t chunk = 256u * 1024u;
    const std::vector<uint8_t> filler = make_packet(
        protocol::packet_type::file_data, chunk - protocol::kPacketHeaderSize);
    std::size_t outstanding = 0;
    while (outstanding + filler.size() <= kFileLimit) {
      expect(link.send_binary(transport_channel::file, filler.data(),
                              filler.size()),
             "filler occupies the file limit again");
      outstanding += filler.size();
    }
    const std::size_t before = writes.size();
    expect(link.send_binary(transport_channel::control, big.data(),
                            big.size()),
           "an oversize control message is held while the window is busy");
    expect(writes.size() == before, "the held oversize message waits");
    // The held bytes are exactly what the panel must report for this session:
    // they are reliable traffic, not video, so they cannot be counted as the
    // video backlog or silently dropped.
    expect(link.control_backlog_bytes() == big.size(),
           "the held control message is reported as control backlog");
    for (std::size_t i = 0; i < outstanding / chunk; ++i) link.note_write(0);
    expect(link.inflight_bytes() == big.size(),
           "the held oversize message leaves once the window is empty");
    expect(link.control_backlog_bytes() == 0,
           "a flushed control message leaves no backlog");
    link.note_write(0);
    expect(link.inflight_bytes() == 0, "and it drains like any other write");
    expect(link.control_backlog_bytes() == 0,
           "a drained control queue reads zero, not a stale peak");
  }

  // The queue is bounded: a peer that stops draining must not grow the host
  // without limit. Crossing the cap closes the transport with an explicit
  // reason instead of silently dropping the bytes.
  {
    bool closed = false;
    std::string reason;
    stream_transport link(
        [](const uint8_t*, std::size_t) { return true; },
        [&closed, &reason](int, const std::string& why) {
          closed = true;
          reason = why;
        },
        "quic", "peer", 0, kWindow);

    const std::size_t chunk = 256u * 1024u;
    const std::vector<uint8_t> filler = make_packet(
        protocol::packet_type::file_data, chunk - protocol::kPacketHeaderSize);
    while (link.inflight_bytes() + filler.size() <= kFileLimit) {
      link.send_binary(transport_channel::file, filler.data(), filler.size());
    }
    const std::vector<uint8_t> burst =
        make_packet(protocol::packet_type::control, 3u * 1024u * 1024u);
    int queued = 0;
    while (queued < 8 && link.send_binary(transport_channel::control,
                                          burst.data(), burst.size())) {
      ++queued;
    }
    expect(queued > 0 && queued < 8, "the queue stops accepting at its cap");
    expect(closed, "crossing the cap closes the transport");
    expect(reason.find("control") != std::string::npos,
           "the close reason names the control backlog");
    expect(!link.is_open(), "a closed transport is not open");
  }

  // A byte-stream relay carries the carrier's own newline-terminated notices
  // on the same bytes as MOLK packets. `relay-closed` is 23 bytes, shorter
  // than a packet header, so it used to sit in the buffer until the idle
  // close: the peer had left but the session stayed alive. At a packet
  // boundary a leading '{' is never payload, so it ends the session at once,
  // even when the notice arrives split across two reads.
  {
    bool closed = false;
    std::string reason;
    std::vector<std::string> texts;
    stream_transport link(
        [](const uint8_t*, std::size_t) { return true; },
        [&closed, &reason](int, const std::string& why) {
          closed = true;
          reason = why;
        },
        "quic", "peer", 0, kWindow);
    link.set_handlers([&texts](const std::string& text) { texts.push_back(text); },
                      nullptr,
                      [&closed, &reason](int, const std::string& why) {
                        closed = true;
                        reason = why;
                      });
    const std::string notice = "{\"type\":\"relay-closed\"}\n";
    link.feed(reinterpret_cast<const uint8_t*>(notice.data()), 11);
    expect(!closed, "a truncated notice waits for the rest of the line");
    link.feed(reinterpret_cast<const uint8_t*>(notice.data()) + 11,
              notice.size() - 11);
    expect(closed, "relay-closed ends a byte-stream session");
    expect(reason == "relay peer left", "the close reason names the peer");
    expect(texts.empty(), "the notice is not delivered as session text");
    expect(!link.is_open(), "the transport is closed after the notice");
  }

  // The notice follows the last packet of a session; the packet must still be
  // delivered before the close, and a packet split across reads stays intact.
  {
    std::vector<std::string> texts;
    bool closed = false;
    std::string reason;
    stream_transport link(
        [](const uint8_t*, std::size_t) { return true; },
        [](int, const std::string&) {}, "quic", "peer", 0, kWindow);
    link.set_handlers(
        [&texts](const std::string& text) { texts.push_back(text); }, nullptr,
        [&closed, &reason](int, const std::string& why) {
          closed = true;
          reason = why;
        });
    const std::vector<uint8_t> packet =
        make_packet(protocol::packet_type::control, 5);
    const std::string notice = "{\"type\":\"relay-closed\"}\n";
    std::vector<uint8_t> tail = packet;
    tail.insert(tail.end(), notice.begin(), notice.end());
    link.feed(tail.data(), packet.size() - 2);
    expect(texts.empty() && !closed, "a partial packet waits");
    link.feed(tail.data() + packet.size() - 2, tail.size() - packet.size() + 2);
    expect(texts.size() == 1, "the packet before the notice is delivered");
    expect(closed && reason == "relay peer left",
           "the notice still closes after a packet");
  }

  // A partial magic prefix is not a notice and must not close: the next read
  // completes it.
  {
    bool closed = false;
    stream_transport link(
        [](const uint8_t*, std::size_t) { return true; },
        [](int, const std::string&) {}, "quic", "peer", 0, kWindow);
    link.set_handlers(nullptr, nullptr,
                      [&closed](int, const std::string&) { closed = true; });
    const std::vector<uint8_t> packet =
        make_packet(protocol::packet_type::control, 1);
    link.feed(packet.data(), 3);
    expect(!closed, "a partial MOLK magic waits");
    link.feed(packet.data() + 3, packet.size() - 3);
    expect(!closed, "a completed packet keeps the session open");
  }

  // Anything else at a packet boundary is a broken carrier and closes now
  // instead of buffering forever.
  {
    bool closed = false;
    std::string reason;
    stream_transport link(
        [](const uint8_t*, std::size_t) { return true; },
        [](int, const std::string&) {}, "quic", "peer", 0, kWindow);
    link.set_handlers(nullptr, nullptr,
                      [&closed, &reason](int, const std::string& why) {
                        closed = true;
                        reason = why;
                      });
    link.feed(reinterpret_cast<const uint8_t*>("XY"), 2);
    expect(closed, "short garbage at a boundary closes the transport");
    expect(reason.find("magic") != std::string::npos,
           "the reason names the missing magic");
  }

  std::printf("stream_transport budget: %d checks, %d failures\n", g_checks,
              g_failures);
  return g_failures == 0 ? 0 : 1;
}
