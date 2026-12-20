// Relay endpoint fallback: the ladder starts the preferred transport, moves
// to the next when an attempt fails before pairing, and only reports a close
// once an active transport is gone.
#include <cstdint>
#include <cstdio>
#include <memory>
#include <sstream>
#include <string>
#include <utility>
#include <vector>

#include "transport/relay_ladder.h"

namespace {

int g_failures = 0;

void expect(bool ok, const char* what) {
  if (!ok) {
    ++g_failures;
    std::fprintf(stderr, "FAIL: %s\n", what);
  }
}

class fake_transport final : public molink::relay_session {
 public:
  /// `announce_ready = false` models an attempt that is still pairing: it has
  /// started but the relay has not sent `relay-ready` yet.
  explicit fake_transport(std::string name, bool fail_on_start,
                          bool announce_ready = true)
      : name_(std::move(name)),
        fail_on_start_(fail_on_start),
        announce_ready_(announce_ready) {}

  const char* name() const override { return name_.c_str(); }
  const char* path() const override { return "relay"; }
  std::string peer_ip() const override { return name_; }
  unsigned int peer_port() const override { return 0; }
  bool is_open() const override { return opened_; }
  bool send_text(const std::string& text) override {
    sends.push_back(text);
    return true;
  }
  bool send_binary(const std::uint8_t*, std::size_t) override {
    ++legacy_binaries;
    return true;
  }
  bool send_text(molink::transport_channel channel,
                 const std::string& text) override {
    channel_texts.emplace_back(channel, text);
    return true;
  }
  bool send_binary(molink::transport_channel channel, const std::uint8_t*,
                   std::size_t len) override {
    channel_binaries.emplace_back(channel, len);
    return true;
  }
  void close(int, const std::string&) override { close_called = true; }
  std::size_t control_backlog_bytes() const override {
    return control_bytes;
  }
  std::size_t video_backlog_bytes() const override { return video_bytes; }
  std::uint64_t take_video_drops() override {
    const std::uint64_t drops = video_drops;
    video_drops = 0;
    return drops;
  }
  void set_handlers(molink::session_transport::text_handler on_text,
                    molink::session_transport::binary_handler,
                    molink::session_transport::close_handler on_close) override {
    text_ = std::move(on_text);
    close_ = std::move(on_close);
  }
  void set_ready_handler(std::function<void()> ready) override {
    ready_cb_ = std::move(ready);
    if (opened_ && ready_cb_) {
      std::function<void()> handler = ready_cb_;
      handler();
    }
  }
  void set_progress_handler(std::function<void()> progress) override {
    progress_cb_ = std::move(progress);
  }
  void start() override {
    if (started) return;
    started = true;
    if (fail_on_start_) {
      close_handler handler = close_;
      if (handler) {
        handler(molink::transport_close::policy, "fake connect failed");
      }
      return;
    }
    if (!announce_ready_) return;   // still pairing
    opened_ = true;
    if (ready_cb_) {
      std::function<void()> handler = ready_cb_;
      handler();
    }
  }

  /// Feeds a text frame the way a transport's read callback would.
  void deliver_text(const std::string& text) {
    text_handler handler = text_;
    if (handler) handler(text);
  }

  void emit_close() {
    close_handler handler = close_;
    if (handler) handler(molink::transport_close::normal, "fake closed");
  }

  void emit_progress() {
    std::function<void()> handler = progress_cb_;
    if (handler) handler();
  }

  void open_now() {
    opened_ = true;
    if (ready_cb_) {
      std::function<void()> handler = ready_cb_;
      handler();
    }
  }

  bool started = false;
  bool close_called = false;
  std::vector<std::string> sends;
  int legacy_binaries = 0;
  std::vector<std::pair<molink::transport_channel, std::string>> channel_texts;
  std::vector<std::pair<molink::transport_channel, std::size_t>>
      channel_binaries;
  std::size_t control_bytes = 0;
  std::size_t video_bytes = 0;
  std::uint64_t video_drops = 0;

 private:
  std::string name_;
  bool fail_on_start_;
  bool announce_ready_;
  bool opened_ = false;
  molink::session_transport::text_handler text_;
  molink::session_transport::close_handler close_;
  std::function<void()> ready_cb_;
  std::function<void()> progress_cb_;
};

std::shared_ptr<molink::relay_session> as_session(
    const std::shared_ptr<fake_transport>& transport) {
  return transport;
}

/// `relay attempt protocol=... result=... reason=...` lines, in order.
std::vector<std::string> lines_of(const std::string& text) {
  std::vector<std::string> out;
  std::istringstream in(text);
  std::string line;
  while (std::getline(in, line)) out.push_back(line);
  return out;
}

std::vector<std::string> attempt_lines(const std::vector<std::string>& log) {
  std::vector<std::string> out;
  for (const std::string& line : log) {
    if (line.rfind("relay attempt ", 0) == 0) out.push_back(line);
  }
  return out;
}

bool starts_with(const std::string& text, const std::string& prefix) {
  return text.rfind(prefix, 0) == 0;
}

}  // namespace

int main() {
  // 1. The preferred endpoint fails; the next one becomes active.
  {
    auto failing = std::make_shared<fake_transport>("quic", true);
    auto working = std::make_shared<fake_transport>("tcp", false);
    std::vector<molink::relay_ladder::factory> factories = {
        [failing] { return as_session(failing); },
        [working] { return as_session(working); },
    };
    molink::relay_ladder ladder(nullptr, std::move(factories));
    bool ready = false;
    int ladder_closes = 0;
    std::vector<std::string> received;
    ladder.set_ready_handler([&] { ready = true; });
    ladder.set_handlers(
        [&](const std::string& text) { received.push_back(text); },
        [](const std::uint8_t*, std::size_t) {},
        [&](int, const std::string&) { ++ladder_closes; });
    ladder.start();
    expect(ready, "the second endpoint becomes ready");
    expect(std::string(ladder.name()) == "tcp", "the active protocol is tcp");
    expect(ladder.is_open(), "the ladder is open once paired");
    expect(working->started, "the second endpoint was started");
    expect(ladder.send_text("hello"), "send after pairing");
    expect(working->sends.empty(),
           "the untyped send does not reach the leg's untyped path");
    expect(working->channel_texts.size() == 1 &&
               working->channel_texts[0].first ==
                   molink::transport_channel::control &&
               working->channel_texts[0].second == "hello",
           "the send reaches the active endpoint as a control message");
    expect(received.empty(), "no text was invented");

    // A late close from the abandoned attempt must not tear down the ladder.
    failing->emit_close();
    expect(ladder.is_open(), "a stale attempt cannot close the ladder");
    expect(ladder_closes == 0, "no close was reported for the stale attempt");

    // The active transport closing is reported.
    working->emit_close();
    expect(ladder_closes == 1, "the active close is reported once");
    expect(!ladder.is_open(), "the ladder is closed after the active close");
  }

  // 2. Every endpoint fails: one close, no ready.
  {
    auto only = std::make_shared<fake_transport>("quic", true);
    std::vector<molink::relay_ladder::factory> factories = {
        [only] { return as_session(only); },
    };
    molink::relay_ladder ladder(nullptr, std::move(factories));
    bool ready = false;
    int closes = 0;
    ladder.set_ready_handler([&] { ready = true; });
    ladder.set_handlers([](const std::string&) {},
                        [](const std::uint8_t*, std::size_t) {},
                        [&](int, const std::string&) { ++closes; });
    ladder.start();
    expect(!ready, "no endpoint became ready");
    expect(closes == 1, "the ladder reports one final close");
    expect(!ladder.is_open(), "a failed ladder is not open");
  }

  // 3. A transport that fails from inside its own data callback must outlive
  //    that callback. Letting the last reference go there frees the WebSocket
  //    parser while the frame it is dispatching is still on the stack -- the
  //    h3 relay crash of 2026-10-29 (trampoline_frame with a null argument).
  {
    std::weak_ptr<fake_transport> first_weak;
    fake_transport* first_raw = nullptr;
    auto working = std::make_shared<fake_transport>("tcp", false);
    std::vector<molink::relay_ladder::factory> factories = {
        [&first_weak, &first_raw] {
          auto transport = std::make_shared<fake_transport>(
              "h3", false, /*announce_ready=*/false);
          first_weak = transport;
          first_raw = transport.get();
          return as_session(transport);   // only the ladder keeps it alive
        },
        [working] { return as_session(working); },
    };
    molink::relay_ladder ladder(nullptr, std::move(factories));
    bool ready = false;
    bool alive_in_callback = false;
    ladder.set_ready_handler([&] { ready = true; });
    ladder.set_handlers(
        [&](const std::string&) {
          // This runs inside the transport's read callback: the relay answered
          // and the ladder decides to give up on this endpoint right here.
          first_raw->emit_close();
          alive_in_callback = !first_weak.expired();
        },
        [](const std::uint8_t*, std::size_t) {},
        [](int, const std::string&) {});
    ladder.start();
    expect(first_raw != nullptr, "the first endpoint was created");
    if (first_raw != nullptr) first_raw->deliver_text("relay-error");
    expect(alive_in_callback,
           "the abandoned transport outlives its own data callback");
    expect(ready, "the ladder falls through to the next endpoint");
  }

  // 4. No factories at all also closes exactly once.
  {
    molink::relay_ladder ladder(nullptr, {});
    int closes = 0;
    ladder.set_handlers([](const std::string&) {},
                        [](const std::uint8_t*, std::size_t) {},
                        [&](int, const std::string&) { ++closes; });
    ladder.start();
    expect(closes == 1, "an empty ladder closes once");
  }

  // 5. The ladder prints one structured line per attempt, so a probe can
  //    assert which protocol actually carried the relay path. Fail then ok:
  //    two attempt lines, the second one a success on the working protocol.
  {
    std::ostringstream log;
    auto failing = std::make_shared<fake_transport>("quic", true);
    auto working = std::make_shared<fake_transport>("tcp", false);
    std::vector<molink::relay_ladder::factory> factories = {
        [failing] { return as_session(failing); },
        [working] { return as_session(working); },
    };
    molink::relay_ladder ladder(
        nullptr, std::move(factories), 6000,
        [&log](const std::string& line) { log << line << "\n"; });
    ladder.set_ready_handler([] {});
    ladder.set_handlers([](const std::string&) {},
                        [](const std::uint8_t*, std::size_t) {},
                        [](int, const std::string&) {});
    ladder.start();

    const std::vector<std::string> lines = attempt_lines(lines_of(log.str()));
    expect(lines.size() == 2, "one attempt line per factory try");
    if (lines.size() == 2) {
      expect(starts_with(lines[0], "relay attempt protocol=quic result=fail "),
             "the first attempt names quic and fails");
      expect(starts_with(lines[1], "relay attempt protocol=tcp result=ok "),
             "the second attempt names tcp and succeeds");
      expect(lines[1].find("reason=ready") != std::string::npos,
             "the successful attempt reports a reason");
    }
    // The exhausted line belongs to a ladder with nowhere left to fall.
    expect(log.str().find("relay ladder exhausted") == std::string::npos,
           "a paired ladder never reports exhaustion");
  }

  // 6. Every rung fails: one attempt line per factory plus the exhaustion
  //    line carrying the try count.
  {
    std::ostringstream log;
    auto first = std::make_shared<fake_transport>("quic", true);
    auto second = std::make_shared<fake_transport>("h3", true);
    std::vector<molink::relay_ladder::factory> factories = {
        [first] { return as_session(first); },
        [second] { return as_session(second); },
    };
    molink::relay_ladder ladder(
        nullptr, std::move(factories), 6000,
        [&log](const std::string& line) { log << line << "\n"; });
    ladder.set_handlers([](const std::string&) {},
                        [](const std::uint8_t*, std::size_t) {},
                        [](int, const std::string&) {});
    ladder.start();
    const std::string text = log.str();
    const std::vector<std::string> lines = attempt_lines(lines_of(text));
    expect(lines.size() == 2, "two failed attempts are both reported");
    if (lines.size() == 2) {
      expect(starts_with(lines[0], "relay attempt protocol=quic result=fail "),
             "quic failed");
      expect(starts_with(lines[1], "relay attempt protocol=h3 result=fail "),
             "the fallback rung failed too");
    }
    expect(text.find("relay ladder exhausted tries=2\n") != std::string::npos,
           "exhaustion reports the number of tries");
  }

  // 7. A relay acknowledgement is progress: it reaches the manager (so the
  //    page extends its connect watchdog) without marking the ladder ready.
  {
    auto first = std::make_shared<fake_transport>("quic", false,
                                                  /*announce_ready=*/false);
    auto working = std::make_shared<fake_transport>("tcp", false);
    std::vector<molink::relay_ladder::factory> factories = {
        [first] { return as_session(first); },
        [working] { return as_session(working); },
    };
    molink::relay_ladder ladder(nullptr, std::move(factories));
    int progress = 0;
    bool ready = false;
    ladder.set_ready_handler([&] { ready = true; });
    ladder.set_progress_handler([&] { ++progress; });
    ladder.set_handlers([](const std::string&) {},
                        [](const std::uint8_t*, std::size_t) {},
                        [](int, const std::string&) {});
    ladder.start();
    first->emit_progress();
    first->emit_progress();
    expect(progress == 1, "the acknowledgement is reported once");
    expect(!ready, "the ladder is not ready until the peer pairs");
    expect(!working->started, "an acknowledged endpoint is not abandoned");
    first->open_now();
    expect(ready, "the acknowledged endpoint still becomes ready");
    expect(std::string(ladder.name()) == "quic",
           "the active protocol is the acknowledged one");
  }

  // 8. The ladder reports the active relay's control queue, not a failed
  //    rung's and not zero while a carrier is live.
  {
    auto failing = std::make_shared<fake_transport>("quic", true);
    auto working = std::make_shared<fake_transport>("tcp", false);
    failing->control_bytes = 64;
    working->control_bytes = 32;
    std::vector<molink::relay_ladder::factory> factories = {
        [failing] { return as_session(failing); },
        [working] { return as_session(working); },
    };
    molink::relay_ladder ladder(nullptr, std::move(factories));
    expect(ladder.control_backlog_bytes() == 0,
           "an unpaired ladder reports no control backlog");
    ladder.set_ready_handler([] {});
    ladder.set_handlers([](const std::string&) {},
                        [](const std::uint8_t*, std::size_t) {},
                        [](int, const std::string&) {});
    ladder.start();
    expect(ladder.control_backlog_bytes() == 32,
           "the active endpoint's control backlog is reported through the ladder");
    working->control_bytes = 7;
    expect(ladder.control_backlog_bytes() == 7,
           "the ladder follows the active endpoint's control queue");
    ladder.close(1000, "done");
    expect(ladder.control_backlog_bytes() == 0,
           "a closed ladder reports no control backlog");
  }

  // 9. The ladder reports the active endpoint's video backlog and drains its
  //    drop counter; an unpaired ladder and a failed rung's queue stay out.
  {
    auto failing = std::make_shared<fake_transport>("quic", true);
    auto working = std::make_shared<fake_transport>("tcp", false);
    failing->video_bytes = 4096;
    failing->video_drops = 5;
    working->video_bytes = 1024;
    working->video_drops = 2;
    std::vector<molink::relay_ladder::factory> factories = {
        [failing] { return as_session(failing); },
        [working] { return as_session(working); },
    };
    molink::relay_ladder ladder(nullptr, std::move(factories));
    expect(ladder.video_backlog_bytes() == 0,
           "an unpaired ladder reports no video backlog");
    expect(ladder.take_video_drops() == 0,
           "an unpaired ladder reports no video drops");
    ladder.set_ready_handler([] {});
    ladder.set_handlers([](const std::string&) {},
                        [](const std::uint8_t*, std::size_t) {},
                        [](int, const std::string&) {});
    ladder.start();
    expect(ladder.video_backlog_bytes() == 1024,
           "the active endpoint's video backlog is reported through the ladder");
    expect(ladder.take_video_drops() == 2,
           "the ladder drains the active endpoint's video drops");
    expect(ladder.take_video_drops() == 0,
           "take_video_drops consumes the counter");
    working->video_bytes = 2048;
    working->video_drops = 9;
    expect(ladder.video_backlog_bytes() == 2048,
           "the ladder follows the active endpoint's video queue");
    expect(ladder.take_video_drops() == 9,
           "the ladder follows the active endpoint's drop counter");
    ladder.close(1000, "done");
    expect(ladder.video_backlog_bytes() == 0,
           "a closed ladder reports no video backlog");
    expect(ladder.take_video_drops() == 0,
           "a closed ladder reports no video drops");
  }

  // 10. Channel-aware sends keep their channel through the ladder. The
  //     h2/h3 relay legs enforce their write-window shares and control
  //     accounting only on the channel overload, so letting these fall back
  //     to the untyped send would bypass the window on the relay path.
  {
    auto failing = std::make_shared<fake_transport>("quic", true);
    auto working = std::make_shared<fake_transport>("tcp", false);
    std::vector<molink::relay_ladder::factory> factories = {
        [failing] { return as_session(failing); },
        [working] { return as_session(working); },
    };
    molink::relay_ladder ladder(nullptr, std::move(factories));
    const std::uint8_t payload[8] = {0x4d, 0x4f, 0x4c, 0x4b, 0, 0, 0, 0};
    expect(!ladder.send_binary(molink::transport_channel::file, payload,
                               sizeof(payload)),
           "an unpaired ladder rejects a channel binary send");
    expect(!ladder.send_text(molink::transport_channel::control, "ping"),
           "an unpaired ladder rejects a channel text send");
    ladder.set_ready_handler([] {});
    ladder.set_handlers([](const std::string&) {},
                        [](const std::uint8_t*, std::size_t) {},
                        [](int, const std::string&) {});
    ladder.start();
    expect(ladder.send_binary(molink::transport_channel::file, payload,
                              sizeof(payload)),
           "a paired ladder carries a file binary send");
    expect(ladder.send_binary(molink::transport_channel::video, payload,
                              sizeof(payload)),
           "a paired ladder carries a video binary send");
    expect(ladder.send_text(molink::transport_channel::control, "ping"),
           "a paired ladder carries a control text send");
    expect(failing->channel_binaries.empty() &&
               failing->channel_texts.empty(),
           "the failed rung receives no channel sends");
    expect(working->channel_binaries.size() == 2,
           "both binary channel sends reach the active endpoint");
    expect(working->channel_binaries.size() >= 1 &&
               working->channel_binaries[0].first ==
                   molink::transport_channel::file &&
               working->channel_binaries[0].second == sizeof(payload),
           "the file channel is preserved through the ladder");
    expect(working->channel_binaries.size() >= 2 &&
               working->channel_binaries[1].first ==
                   molink::transport_channel::video &&
               working->channel_binaries[1].second == sizeof(payload),
           "the video channel is preserved through the ladder");
    expect(working->channel_texts.size() == 1 &&
               working->channel_texts[0].first ==
                   molink::transport_channel::control &&
               working->channel_texts[0].second == "ping",
           "the control channel text is preserved through the ladder");
    ladder.close(1000, "done");
    expect(!ladder.send_binary(molink::transport_channel::file, payload,
                               sizeof(payload)),
           "a closed ladder rejects a channel binary send");
    expect(!ladder.send_text(molink::transport_channel::control, "ping"),
           "a closed ladder rejects a channel text send");
    expect(working->channel_binaries.size() == 2 &&
               working->channel_texts.size() == 1,
           "no channel send reaches the endpoint after close");
  }

  // 11. The legacy untyped sends keep their channel too. The browser proxy
  //     forwards page traffic through send_text/send_binary(data, len); if the
  //     ladder parks that on the leg's untyped path, the h2/h3 relay legs skip
  //     admission and the control ledger again. Text is control; binary is
  //     classified by its MOLK packet header.
  {
    auto failing = std::make_shared<fake_transport>("quic", true);
    auto working = std::make_shared<fake_transport>("tcp", false);
    std::vector<molink::relay_ladder::factory> factories = {
        [failing] { return as_session(failing); },
        [working] { return as_session(working); },
    };
    molink::relay_ladder ladder(nullptr, std::move(factories));
    auto packet = [](std::uint8_t type) {
      std::vector<std::uint8_t> bytes(32, 0);
      bytes[0] = 'M';
      bytes[1] = 'O';
      bytes[2] = 'L';
      bytes[3] = 'K';
      bytes[4] = 1;
      bytes[5] = type;
      return bytes;
    };
    const std::vector<std::uint8_t> file_packet = packet(0x12);   // file_data
    const std::vector<std::uint8_t> voice_packet = packet(0x14);  // voice
    const std::vector<std::uint8_t> frame_packet = packet(0x02);  // frame
    const std::vector<std::uint8_t> input_packet = packet(0x10);  // input
    const std::string blob = "not a molk packet";
    expect(!ladder.send_text("legacy before pairing") &&
               !ladder.send_binary(file_packet.data(), file_packet.size()),
           "an unpaired ladder rejects legacy sends");

    ladder.set_ready_handler([] {});
    ladder.set_handlers([](const std::string&) {},
                        [](const std::uint8_t*, std::size_t) {},
                        [](int, const std::string&) {});
    ladder.start();
    expect(ladder.send_text("legacy control"),
           "a paired ladder sends legacy text");
    expect(ladder.send_binary(file_packet.data(), file_packet.size()),
           "a paired ladder sends a legacy file packet");
    expect(ladder.send_binary(voice_packet.data(), voice_packet.size()),
           "a paired ladder sends a legacy voice packet");
    expect(ladder.send_binary(frame_packet.data(), frame_packet.size()),
           "a paired ladder sends a legacy frame packet");
    expect(ladder.send_binary(input_packet.data(), input_packet.size()),
           "a paired ladder sends a legacy input packet");
    expect(ladder.send_binary(
               reinterpret_cast<const std::uint8_t*>(blob.data()),
               blob.size()),
           "a paired ladder sends a non-packet blob");

    expect(failing->channel_binaries.empty() && failing->channel_texts.empty() &&
               failing->legacy_binaries == 0 && failing->sends.empty(),
           "the failed rung receives no legacy sends");
    expect(working->sends.empty() && working->legacy_binaries == 0,
           "legacy sends stay off the leg's untyped path");
    expect(working->channel_texts.size() == 1 &&
               working->channel_texts[0].first ==
                   molink::transport_channel::control &&
               working->channel_texts[0].second == "legacy control",
           "legacy text reaches the active endpoint as control");
    expect(working->channel_binaries.size() == 5,
           "every legacy binary send reaches the active endpoint once");
    if (working->channel_binaries.size() == 5) {
      expect(working->channel_binaries[0].first ==
                     molink::transport_channel::file &&
                 working->channel_binaries[0].second == file_packet.size(),
             "a file_data packet is classified as the file channel");
      expect(working->channel_binaries[1].first ==
                     molink::transport_channel::audio &&
                 working->channel_binaries[1].second == voice_packet.size(),
             "a voice packet is classified as the audio channel");
      expect(working->channel_binaries[2].first ==
                     molink::transport_channel::video &&
                 working->channel_binaries[2].second == frame_packet.size(),
             "a frame packet is classified as the video channel");
      expect(working->channel_binaries[3].first ==
                     molink::transport_channel::control &&
                 working->channel_binaries[3].second == input_packet.size(),
             "an input packet is classified as the control channel");
      expect(working->channel_binaries[4].first ==
                     molink::transport_channel::control &&
                 working->channel_binaries[4].second == blob.size(),
             "a blob without a packet header is treated as control");
    }
    ladder.close(1000, "done");
    expect(!ladder.send_text("legacy after close") &&
               !ladder.send_binary(file_packet.data(), file_packet.size()),
           "a closed ladder rejects legacy sends");
    expect(working->channel_texts.size() == 1 &&
               working->channel_binaries.size() == 5,
           "no legacy send reaches the endpoint after close");
  }

  std::printf("relay ladder: %s\n", g_failures == 0 ? "PASS" : "FAIL");
  return g_failures == 0 ? 0 : 1;
}
