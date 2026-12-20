// Checks the relay/ICE split. File data and legacy AV1 patches stay on the
// reliable relay; keyframes, tile refreshes, tile clocks and repair requests
// follow the video on ICE once it is active, so a relay that goes half-open
// after the P2P upgrade cannot silently swallow the packets that keep the
// picture decodable. The receiving switchable still accepts the old repair set
// from the relay, for peers that have not been updated yet.

#include <cstdint>
#include <cstdio>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include "p2p/ice_grace.h"
#include "protocol/frame_packet.h"
#include "transport/channel_scheduler.h"
#include "transport/switchable_transport.h"
#include "transport/relay_write_budget.h"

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

class fake_transport final : public session_transport {
 public:
  explicit fake_transport(std::string label) : label_(std::move(label)) {}

  const char* name() const override { return label_.c_str(); }
  std::string peer_ip() const override { return label_; }
  unsigned int peer_port() const override { return 0; }
  bool is_open() const override { return open_; }
  transport_capabilities capabilities() const override {
    transport_capabilities value;
    value.independent_video = label_ == "ice";
    value.unreliable_video = label_ == "ice";
    return value;
  }
  bool send_text(const std::string& text) override {
    if (peer) peer->receive_text(text);
    sent_text.push_back(text);
    return open_;
  }
  bool send_binary(const uint8_t* data, std::size_t len) override {
    sent_binary.emplace_back(data, data + len);
    return open_;
  }
  bool send_text(transport_channel channel,
                 const std::string& text) override {
    sent_text_channels.push_back(channel);
    return send_text(text);
  }
  bool send_binary(transport_channel channel, const uint8_t* data,
                   std::size_t len) override {
    sent_binary_channels.push_back(channel);
    return send_binary(data, len);
  }
  void close(int, const std::string&) override { open_ = false; }
  std::size_t video_backlog_bytes() const override { return backlog_bytes; }
  std::uint64_t take_video_drops() override {
    const std::uint64_t drops = video_drops;
    video_drops = 0;
    return drops;
  }
  std::size_t control_backlog_bytes() const override {
    return control_bytes;
  }
  void set_handlers(text_handler on_text, binary_handler on_binary,
                    close_handler on_close) override {
    text_ = std::move(on_text);
    binary_ = std::move(on_binary);
    close_ = std::move(on_close);
  }

  void receive_text(const std::string& text) {
    if (text_) text_(text);
  }
  void receive_binary(const std::vector<uint8_t>& bytes) {
    if (binary_) binary_(bytes.data(), bytes.size());
  }
  void receive_close() { receive_close(1001, "link closed"); }
  void receive_close(int code, const std::string& reason) {
    open_ = false;
    if (close_) close_(code, reason);
  }

  fake_transport* peer = nullptr;
  std::vector<std::string> sent_text;
  std::vector<std::vector<uint8_t>> sent_binary;
  std::vector<transport_channel> sent_text_channels;
  std::vector<transport_channel> sent_binary_channels;
  std::size_t backlog_bytes = 0;
  std::size_t control_bytes = 0;
  std::uint64_t video_drops = 0;

 private:
  std::string label_;
  bool open_ = true;
  text_handler text_;
  binary_handler binary_;
  close_handler close_;
};

std::vector<uint8_t> packet(uint8_t type, uint16_t flags,
                            const std::string& payload) {
  std::vector<uint8_t> bytes;
  std::string err;
  protocol::encode_packet_into(
      bytes, type, flags, 1, 1, 1000,
      reinterpret_cast<const uint8_t*>(payload.data()), payload.size(), err);
  return bytes;
}

std::string frame_payload(uint8_t codec, uint8_t frame_flags,
                          bool with_tile) {
  protocol::frame_header header;
  header.frame_seq = 7;
  header.codec = codec;
  header.flags = frame_flags;
  header.screen_w = 256;
  header.screen_h = 128;
  header.tile_w = 128;
  header.tile_h = 128;
  std::vector<protocol::tile_blob> tiles;
  if (with_tile) {
    protocol::tile_blob tile;
    tile.x = 0;
    tile.y = 0;
    tile.w = 128;
    tile.h = 128;
    tile.flags = protocol::kTileFlagChanged;
    tile.data.assign(128 * 128 * 4, 0x40);
    tiles.push_back(std::move(tile));
  }
  std::vector<uint8_t> out;
  std::string err;
  protocol::build_frame_payload(header, tiles, out, err);
  return std::string(out.begin(), out.end());
}

std::vector<uint8_t> keyframe_packet() {
  return packet(static_cast<uint8_t>(protocol::packet_type::frame), 0,
                frame_payload(static_cast<uint8_t>(protocol::codec::bgra),
                              protocol::kFrameFlagKeyframe, true));
}

std::vector<uint8_t> delta_packet() {
  return packet(static_cast<uint8_t>(protocol::packet_type::frame), 0,
                frame_payload(static_cast<uint8_t>(protocol::codec::bgra),
                              protocol::kFrameFlagPartial, true));
}

std::vector<uint8_t> av1_packet() {
  return packet(static_cast<uint8_t>(protocol::packet_type::frame), 0,
                frame_payload(static_cast<uint8_t>(protocol::codec::av1),
                              protocol::kFrameFlagPartial, true));
}

std::vector<uint8_t> tile_refresh_packet() {
  return packet(static_cast<uint8_t>(protocol::packet_type::frame),
                protocol::kPacketFlagTileRefresh,
                frame_payload(static_cast<uint8_t>(protocol::codec::bgra),
                              protocol::kFrameFlagPartial, true));
}

std::vector<uint8_t> tile_clock_packet() {
  return packet(static_cast<uint8_t>(protocol::packet_type::tile_clock), 0,
                std::string(8 + 8, '\0'));
}

std::vector<uint8_t> file_data_packet() {
  return packet(static_cast<uint8_t>(protocol::packet_type::file_data), 0,
                std::string(16, 'x'));
}

void test_relay_split() {
  auto relay = std::make_shared<fake_transport>("relay");
  auto ice = std::make_shared<fake_transport>("ice");
  auto switcher = std::make_shared<switchable_transport>(relay);

  std::vector<std::string> texts;
  std::vector<std::vector<uint8_t>> binaries;
  switcher->set_handlers(
      [&texts](const std::string& text) { texts.push_back(text); },
      [&binaries](const uint8_t* data, std::size_t len) {
        binaries.emplace_back(data, data + len);
      },
      [](int, const std::string&) {});

  // Before the switch every packet arrives on the relay.
  relay->receive_text("{\"type\":\"ping\"}");
  relay->receive_binary(delta_packet());
  expect(texts.size() == 1 && binaries.size() == 1,
         "relay is fully read before the switch");

  // Outbound repairs also start on the relay, where they are reliable.
  const auto early_keyframe = keyframe_packet();
  switcher->send_text("{\"type\":\"request-tiles\",\"tiles\":[]}");
  switcher->send_binary(early_keyframe.data(), early_keyframe.size());
  expect(relay->sent_text.size() == 1 && relay->sent_binary.size() == 1 &&
             ice->sent_text.empty() && ice->sent_binary.empty(),
         "before the switch repairs use the relay");
  relay->sent_text.clear();
  relay->sent_binary.clear();
  relay->sent_text_channels.clear();
  relay->sent_binary_channels.clear();

  texts.clear();
  binaries.clear();
  switcher->set_ice(ice);
  expect(switcher->switched(), "transport switches to ICE");

  // Reliable traffic keeps using the relay after the switch.
  relay->receive_text("{\"type\":\"request-tiles\",\"tiles\":[]}");
  relay->receive_text("{\"type\":\"request-keyframe\"}");
  relay->receive_binary(keyframe_packet());
  relay->receive_binary(av1_packet());
  relay->receive_binary(tile_refresh_packet());
  relay->receive_binary(tile_clock_packet());
  relay->receive_binary(file_data_packet());
  expect(texts.size() == 2, "repair requests are accepted from the relay");
  expect(binaries.size() == 5,
         "keyframe/AV1/refresh/clock/file data are accepted from the relay");

  // Deltas stay on ICE, while relay control queued before switching is valid.
  texts.clear();
  binaries.clear();
  relay->receive_text("{\"type\":\"ping\"}");
  relay->receive_text("{ \"tiles\": [], \"type\" : \"request-tiles\" }");
  relay->receive_text("{ \"type\" : \"request-keyframe\" }");
  relay->receive_text("{ \"type\": \"file\", \"action\": \"eof\", \"id\": 1 }");
  relay->receive_text("{ \"type\": \"input\", \"kind\": \"key\" }");
  relay->receive_binary(delta_packet());
  expect(texts.size() == 5 && binaries.empty(),
         "late relay control and spaced legacy JSON survive an asymmetric switch");

  texts.clear();
  ice->receive_text("{\"type\":\"ping\"}");
  ice->receive_binary(delta_packet());
  expect(texts.size() == 1 && binaries.size() == 1,
         "ICE carries deltas and ordinary text");

  // Outbound: once ICE is active, everything that keeps the picture
  // decodable follows the video. The relay keeps only file data and legacy
  // AV1 patches.
  relay->sent_text.clear();
  relay->sent_binary.clear();
  relay->sent_text_channels.clear();
  relay->sent_binary_channels.clear();
  ice->sent_text.clear();
  ice->sent_binary.clear();
  ice->sent_text_channels.clear();
  ice->sent_binary_channels.clear();
  switcher->send_text("{\"type\":\"request-tiles\",\"tiles\":[]}");
  switcher->send_text("{\"type\":\"request-keyframe\"}");
  switcher->send_text("{\"type\":\"ping\"}");
  const auto delta = delta_packet();
  switcher->send_binary(delta.data(), delta.size());
  const auto keyframe = keyframe_packet();
  switcher->send_binary(keyframe.data(), keyframe.size());
  const auto refresh = tile_refresh_packet();
  switcher->send_binary(refresh.data(), refresh.size());
  const auto clock = tile_clock_packet();
  switcher->send_binary(clock.data(), clock.size());
  expect(relay->sent_text.empty() && ice->sent_text.size() == 3,
         "repair requests and ordinary text follow video on ICE");
  expect(relay->sent_binary.empty() && ice->sent_binary.size() == 4,
         "keyframe/refresh/clock/delta use ICE");

  relay->sent_text.clear();
  relay->sent_binary.clear();
  relay->sent_text_channels.clear();
  relay->sent_binary_channels.clear();
  ice->sent_text.clear();
  ice->sent_binary.clear();
  ice->sent_text_channels.clear();
  ice->sent_binary_channels.clear();
  const auto file = file_data_packet();
  const auto av1 = av1_packet();
  switcher->send_text(transport_channel::control, "{\"type\":\"ping\"}");
  switcher->send_binary(transport_channel::file, file.data(), file.size());
  switcher->send_binary(transport_channel::video, av1.data(), av1.size());
  switcher->send_binary(transport_channel::video, delta.data(), delta.size());
  expect(relay->sent_binary.size() == 2 && ice->sent_binary.size() == 1,
         "file and a legacy non-refresh AV1 frame use relay, video uses ICE");
  expect(ice->sent_text_channels.size() == 1 &&
             ice->sent_text_channels.front() == transport_channel::control,
         "explicit control channel uses active transport");
}

/// Port forwarding sends forward-open/close as text on the file channel so it
/// stays ordered with forward_data. Once ICE is active forward_data rides the
/// relay, so the exchange itself has to stay on the relay's file channel too.
void test_file_channel_text_follows_file_carrier() {
  auto relay = std::make_shared<fake_transport>("relay");
  auto ice = std::make_shared<fake_transport>("ice");
  auto switcher = std::make_shared<switchable_transport>(relay);

  const std::string forward_open =
      "{\"type\":\"forward-open\",\"stream\":1,\"host\":\"127.0.0.1\","
      "\"port\":22}";
  expect(switcher->send_text(transport_channel::file, forward_open),
         "file-channel text succeeds before the switch");
  expect(relay->sent_text_channels.size() == 1 &&
             relay->sent_text_channels.front() == transport_channel::file &&
             relay->sent_text.front() == forward_open,
         "before the switch file-channel text lands on the relay's file lane");
  relay->sent_text.clear();
  relay->sent_text_channels.clear();

  switcher->set_ice(ice);
  expect(switcher->send_text(transport_channel::file, forward_open),
         "file-channel text succeeds after the switch");
  expect(relay->sent_text.size() == 1 &&
             relay->sent_text_channels.front() == transport_channel::file &&
             ice->sent_text.empty(),
         "after the switch file-channel text stays on the relay with files");
  switcher->send_text(transport_channel::control, "{\"type\":\"ping\"}");
  expect(ice->sent_text.size() == 1 &&
             ice->sent_text_channels.front() == transport_channel::control &&
             relay->sent_text.size() == 1,
         "control text still follows the active carrier");
}

std::vector<uint8_t> forwarded_packet() {
  return packet(static_cast<uint8_t>(protocol::packet_type::forward_data), 0,
                std::string(16, 'f'));
}

std::vector<uint8_t> audio_packet() {
  return packet(static_cast<uint8_t>(protocol::packet_type::audio), 0,
                std::string(24, 'a'));
}

/// The untyped send_text/send_binary path is what the browser proxy and any
/// other legacy caller still uses. It has to end on the same carrier and with
/// the same channel as the channel overload: clipping the tag turns every
/// forwarded file chunk into an untagged send on the active (ICE) carrier.
void test_legacy_send_classifies_channel() {
  auto relay = std::make_shared<fake_transport>("relay");
  auto ice = std::make_shared<fake_transport>("ice");
  auto switcher = std::make_shared<switchable_transport>(relay);
  switcher->set_ice(ice);

  const auto file = file_data_packet();
  const auto forwarded = forwarded_packet();
  const auto audio = audio_packet();
  const auto delta = delta_packet();
  const auto keyframe = keyframe_packet();
  const std::string control_text = "{\"type\":\"ping\"}";
  const std::string raw = "not-a-molk-packet";

  expect(switcher->send_text(control_text), "legacy text send succeeds");
  expect(switcher->send_binary(file.data(), file.size()),
         "legacy file send succeeds");
  expect(switcher->send_binary(forwarded.data(), forwarded.size()),
         "legacy forwarded file send succeeds");
  expect(switcher->send_binary(audio.data(), audio.size()),
         "legacy audio send succeeds");
  expect(switcher->send_binary(delta.data(), delta.size()),
         "legacy delta send succeeds");
  expect(switcher->send_binary(keyframe.data(), keyframe.size()),
         "legacy keyframe send succeeds");
  expect(switcher->send_binary(
             reinterpret_cast<const uint8_t*>(raw.data()), raw.size()),
         "legacy unheadered bytes send succeeds");

  expect(ice->sent_text_channels.size() == 1 &&
             ice->sent_text_channels.front() == transport_channel::control,
         "legacy text is tagged control on ICE");
  expect(ice->sent_binary_channels.size() == 4 &&
             ice->sent_binary_channels.at(0) == transport_channel::audio &&
             ice->sent_binary_channels.at(1) == transport_channel::video &&
             ice->sent_binary_channels.at(2) == transport_channel::video &&
             ice->sent_binary_channels.at(3) == transport_channel::control,
         "legacy audio/delta/keyframe/unheadered bytes keep their tags on ICE");
  expect(relay->sent_binary_channels.size() == 2 &&
             relay->sent_binary_channels.at(0) == transport_channel::file &&
             relay->sent_binary_channels.at(1) == transport_channel::file,
         "legacy file and forwarded data land on the relay's file channel");
  expect(ice->sent_binary.size() == 4 && relay->sent_binary.size() == 2 &&
             relay->sent_text.empty(),
         "legacy routing matches the channel API byte for byte");
}

void test_switched_session_reports_relay_video_backlog() {
  auto relay = std::make_shared<fake_transport>("relay");
  auto ice = std::make_shared<fake_transport>("ice");
  auto switcher = std::make_shared<switchable_transport>(relay);

  relay->backlog_bytes = 512 * 1024;
  expect(switcher->video_backlog_bytes() == 512 * 1024,
         "before the switch the shared relay queue is counted once");

  switcher->set_ice(ice);
  ice->backlog_bytes = 96 * 1024;
  expect(switcher->video_backlog_bytes() == 608 * 1024,
         "after the switch the relay queue still counts toward the backlog");

  // Keyframes and the tile clock stay on the relay. A backed-up relay with an
  // idle ICE path is still over the 512 KiB tile pressure threshold.
  relay->backlog_bytes = 700 * 1024;
  ice->backlog_bytes = 0;
  expect(switcher->video_backlog_bytes() == 700 * 1024,
         "a full relay queue alone crosses the tile pressure threshold");

  relay->backlog_bytes = 0;
  ice->backlog_bytes = 0;
  expect(switcher->video_backlog_bytes() == 0,
         "both queues drained reports zero backlog");
}

void test_video_drops_follow_both_carriers() {
  auto relay = std::make_shared<fake_transport>("relay");
  auto ice = std::make_shared<fake_transport>("ice");
  auto switcher = std::make_shared<switchable_transport>(relay);

  relay->video_drops = 3;
  expect(switcher->take_video_drops() == 3,
         "before the switch the shared relay's drops are drained once");
  expect(switcher->take_video_drops() == 0,
         "take_video_drops consumes the counter");

  relay->video_drops = 5;
  ice->video_drops = 4;
  switcher->set_ice(ice);
  expect(switcher->take_video_drops() == 9,
         "after the switch drops on both carriers are drained");
  expect(switcher->take_video_drops() == 0,
         "both drop counters are empty after the drain");

  ice->video_drops = 2;
  expect(switcher->take_video_drops() == 2,
         "a drop on the active carrier alone is reported");
  relay->video_drops = 7;
  expect(switcher->take_video_drops() == 7,
         "a drop on the relay carrier alone is reported");
}

void test_control_backlog_follows_the_active_carrier() {
  auto relay = std::make_shared<fake_transport>("relay");
  auto ice = std::make_shared<fake_transport>("ice");
  auto switcher = std::make_shared<switchable_transport>(relay);

  relay->control_bytes = 48;
  expect(switcher->control_backlog_bytes() == 48,
         "before the switch the relay's control queue is this session's");

  switcher->set_ice(ice);
  ice->control_bytes = 120;
  expect(switcher->control_backlog_bytes() == 120,
         "after the switch only the active carrier's control queue counts");

  relay->control_bytes = 0;
  expect(switcher->control_backlog_bytes() == 120,
         "draining the relay side leaves the active control queue alone");

  ice->control_bytes = 0;
  expect(switcher->control_backlog_bytes() == 0,
         "an idle active carrier reports no control backlog");
}

void test_ice_disconnect_grace_debounces_recovery() {
  using molink::ice_disconnect_grace;
  ice_disconnect_grace grace;
  int closes = 0;
  const auto observe = [&grace, &closes](bool failed, bool disconnected,
                                         uint64_t now) {
    if (grace.observe(failed, disconnected, now) ==
        ice_disconnect_grace::result::close_now) {
      ++closes;
    }
  };

  // A one-second blip that recovers to CONNECTED/COMPLETED must not end the
  // session: libjuice reports DISCONNECTED for a consent failure or a roam.
  observe(false, true, 1000);
  expect(grace.waiting(), "DISCONNECTED starts the grace period");
  observe(false, true, 2000);
  observe(false, false, 2100);
  expect(closes == 0 && !grace.waiting(),
         "a recovered DISCONNECTED never notifies a close");

  // A second blip starts a fresh window rather than inheriting the first.
  observe(false, true, 10000);
  observe(false, true, 14999);
  expect(closes == 0, "the grace period runs for the full five seconds");
  observe(false, true, 15000);
  expect(closes == 1, "a persistent DISCONNECTED closes after the grace period");

  // The callback is one-shot: later ticks and a FAILED cannot close again.
  observe(false, true, 20000);
  observe(true, false, 20001);
  expect(closes == 1, "the close notification fires at most once");

  // FAILED is terminal immediately, without waiting for the grace period.
  ice_disconnect_grace failed_grace;
  int failed_closes = 0;
  const auto observe_failed = [&failed_grace, &failed_closes](
                                  bool failed, bool disconnected,
                                  uint64_t now) {
    if (failed_grace.observe(failed, disconnected, now) ==
        ice_disconnect_grace::result::close_now) {
      ++failed_closes;
    }
  };
  observe_failed(true, false, 100);
  expect(failed_closes == 1, "FAILED closes immediately");
  observe_failed(true, false, 101);
  observe_failed(false, true, 102);
  expect(failed_closes == 1, "FAILED closes exactly once");
}

void test_relay_loss_does_not_send_files_on_ice() {
  auto relay = std::make_shared<fake_transport>("relay");
  auto ice = std::make_shared<fake_transport>("ice");
  auto switcher = std::make_shared<switchable_transport>(relay);
  int closes = 0;
  switcher->set_handlers({}, {}, [&closes](int, const std::string&) { ++closes; });
  switcher->set_ice(ice);
  relay->receive_close();
  const auto file = file_data_packet();
  expect(!switcher->send_binary(file.data(), file.size()) &&
             !switcher->send_binary(transport_channel::file, file.data(), file.size()) &&
             ice->sent_binary.empty(),
         "neither send API puts file data on ICE after relay loss");
  expect(switcher->is_open() && closes == 0,
         "relay loss does not end the active ICE session");
  ice->receive_close();
  ice->receive_close();
  expect(!switcher->is_open() && closes == 1, "ICE close is propagated once");
  switcher.reset();
  ice->receive_close();
  expect(closes == 1, "late link callbacks are ignored after wrapper destruction");
}

void test_asymmetric_peer_switch_preserves_control_once() {
  auto left_relay = std::make_shared<fake_transport>("relay");
  auto right_relay = std::make_shared<fake_transport>("relay");
  auto left_ice = std::make_shared<fake_transport>("ice");
  auto right_ice = std::make_shared<fake_transport>("ice");
  left_relay->peer = right_relay.get();
  right_relay->peer = left_relay.get();
  left_ice->peer = right_ice.get();
  right_ice->peer = left_ice.get();
  auto left = std::make_shared<switchable_transport>(left_relay);
  auto right = std::make_shared<switchable_transport>(right_relay);
  std::vector<std::string> received;
  left->set_handlers([&](const std::string& text) { received.push_back(text); }, {}, {});
  right->set_handlers({}, {}, {});
  left->set_ice(left_ice);
  right->send_text("{\"type\":\"input\",\"key\":\"a\"}");
  expect(received.size() == 1, "a peer still on relay can deliver input after local switch");
  right->set_ice(right_ice);
  right->send_text("{\"type\":\"input\",\"key\":\"b\"}");
  expect(received.size() == 2 && right_relay->sent_text.size() == 1 &&
             right_ice->sent_text.size() == 1,
         "switching sends each control action on exactly one path");
}


// The relay writer drains video before file and gates each channel through
// relay_write_fits(). With one shared bulk setpoint, video refills every freed
// slot and the pull-driven file channel only gets scraps. This drives the real
// scheduler and the real budget function together: video frames are queued as
// the video channel does, 256 KiB file chunks as the file channel does, and
// completed writes free 256 KiB per round. A reserved file share has to turn
// the file channel's share of delivered bytes from near zero into a real slice
// without stopping video altogether.
struct schedule_result {
  std::size_t file_bytes = 0;
  std::size_t video_bytes = 0;
};

schedule_result simulate_relay_drain(std::size_t file_share) {
  constexpr std::size_t window = 1024 * 1024;
  constexpr std::size_t reserved = 256 * 1024;
  constexpr std::size_t drain_per_round = 256 * 1024;
  constexpr int rounds = 400;
  molink::channel_scheduler scheduler;
  std::vector<uint8_t> video_frame(64 * 1024, 0x2a);
  std::vector<uint8_t> file_chunk(256 * 1024, 0x17);
  std::size_t inflight = 0;
  schedule_result result;
  auto feed = [&]() {
    while (scheduler.queued_bytes(transport_channel::video) + video_frame.size() <=
           4 * 1024 * 1024) {
      scheduler.enqueue(transport_channel::video, video_frame.data(),
                        video_frame.size());
    }
    while (scheduler.queued_bytes(transport_channel::file) + file_chunk.size() <=
           4 * 1024 * 1024) {
      scheduler.enqueue(transport_channel::file, file_chunk.data(),
                        file_chunk.size());
    }
  };
  feed();
  for (int round = 0; round < rounds; ++round) {
    feed();
    scheduler.drain(
        [&](const molink::channel_scheduler::message& message) {
          if (!molink::relay_write_fits(message.channel, message.data.size(),
                                        inflight, window, reserved,
                                        file_share)) {
            return false;
          }
          inflight += message.data.size();
          if (message.channel == transport_channel::file) {
            result.file_bytes += message.data.size();
          } else if (message.channel == transport_channel::video) {
            result.video_bytes += message.data.size();
          }
          return true;
        },
        64);
    inflight = inflight > drain_per_round ? inflight - drain_per_round : 0;
  }
  return result;
}
void test_relay_write_budget_reserves_control_space() {
  using molink::transport_channel;
  expect(molink::relay_write_fits(transport_channel::control, 1024, 0),
         "control text fits the write window");
  expect(!molink::relay_write_fits(transport_channel::control, 1024,
                                   1024 * 1024),
         "control text is refused when the window is full");
  expect(!molink::relay_write_fits(transport_channel::file, 1024,
                                   768 * 1024),
         "file writes leave reserved space for control and audio");
  expect(molink::relay_write_fits(transport_channel::control, 1024,
                                  768 * 1024),
         "control writes can use the space reserved from bulk traffic");
  expect(molink::relay_write_fits(transport_channel::video, 2 * 1024 * 1024, 0),
         "an oversized video frame is allowed when nothing else is pending");
  expect(!molink::relay_write_fits(transport_channel::video, 2 * 1024 * 1024,
                                   4096),
         "an oversized video frame is refused once the queue has other data");
  expect(molink::relay_write_fits(transport_channel::file, 512 * 1024, 0),
         "a file block fits the reserved share");
  // With a file share carved out of the bulk window, video stops below the
  // bulk limit and leaves room for file chunks even when the link is full.
  constexpr std::size_t file_share = 128 * 1024;
  expect(!molink::relay_write_fits(transport_channel::video, 64 * 1024,
                                   640 * 1024, 1024 * 1024, 256 * 1024,
                                   file_share),
         "video stops at the bulk window minus the file share");
  expect(molink::relay_write_fits(transport_channel::file, 64 * 1024,
                                  640 * 1024, 1024 * 1024, 256 * 1024,
                                  file_share),
         "a file chunk still fits while video is at its share limit");
  expect(!molink::relay_write_fits(transport_channel::file, 64 * 1024,
                                   768 * 1024, 1024 * 1024, 256 * 1024,
                                   file_share),
         "a full bulk window still refuses file chunks");
  // The websocket relay now uses the same 256 KiB file share as the direct
  // TCP / QUIC / stream writers: video stops at 512 KiB of the 1 MiB window
  // and a file chunk still fits up to the 768 KiB bulk limit.
  constexpr std::size_t relay_share = molink::kRelayWebSocketFileShareBytes;
  expect(!molink::relay_write_fits(transport_channel::video, 64 * 1024,
                                   512 * 1024, 1024 * 1024, 256 * 1024,
                                   relay_share),
         "relay video stops at the window minus 256 KiB reserve and 256 KiB file share");
  expect(molink::relay_write_fits(transport_channel::file, 256 * 1024,
                                  512 * 1024, 1024 * 1024, 256 * 1024,
                                  relay_share),
         "a whole 256 KiB file chunk fits while relay video is saturated");
  expect(molink::relay_write_fits(transport_channel::control, 1024,
                                  768 * 1024, 1024 * 1024, 256 * 1024,
                                  file_share),
         "the file share does not eat the control/audio reserve");
  // A websocket send queue holds whole messages, so it gets a tighter latency
  // budget than the relay writer: the same frame that fits 1 MiB is refused
  // once a third of that is already waiting.
  constexpr std::size_t ws_window = molink::kRelayWebSocketWindowBytes;
  constexpr std::size_t ws_reserved = molink::kRelayWebSocketReserveBytes;
  constexpr std::size_t ws_file_share = molink::kRelayWebSocketFileShareBytes;
  expect(molink::relay_write_fits(transport_channel::video, 64 * 1024, 0,
                                  ws_window, ws_reserved, ws_file_share),
         "a websocket frame fits an empty queue");
  expect(!molink::relay_write_fits(transport_channel::video, 64 * 1024,
                                  200 * 1024, ws_window, ws_reserved,
                                  ws_file_share),
         "a websocket frame is refused once the queue is backed up");
  expect(molink::relay_write_fits(transport_channel::video, 2 * 1024 * 1024, 0,
                                  ws_window, ws_reserved, ws_file_share),
         "a large keyframe still goes out on an empty websocket queue");
  expect(!molink::relay_write_fits(transport_channel::video, 2 * 1024 * 1024,
                                   1024, ws_window, ws_reserved,
                                   ws_file_share),
         "a websocket frame above the video share waits for an empty queue");
  // The direct websocket keeps video at the same 256 KiB as before (the window
  // grew by the file share) and gates file/control on the same split as the
  // other writers: one 256 KiB file chunk fits beside saturated video and
  // control still has its 128 KiB reserve above the 512 KiB bulk limit.
  expect(ws_window - ws_reserved - ws_file_share == 256 * 1024,
         "direct websocket video share stays 256 KiB");
  expect(!molink::relay_write_fits(transport_channel::video, 64 * 1024,
                                   256 * 1024, ws_window, ws_reserved,
                                   ws_file_share),
         "websocket video stops at its 256 KiB share");
  expect(molink::relay_write_fits(transport_channel::file, 256 * 1024,
                                  256 * 1024, ws_window, ws_reserved,
                                  ws_file_share),
         "a 256 KiB websocket file chunk fits while video saturates");
  expect(!molink::relay_write_fits(transport_channel::file, 256 * 1024,
                                   512 * 1024, ws_window, ws_reserved,
                                   ws_file_share),
         "websocket file writes stop at the bulk limit");
  expect(molink::relay_write_fits(transport_channel::control, 1024,
                                  512 * 1024, ws_window, ws_reserved,
                                  ws_file_share),
         "websocket control still fits after video and a file chunk");
  expect(!molink::relay_write_fits(transport_channel::control, 1024,
                                   640 * 1024, ws_window, ws_reserved,
                                   ws_file_share),
         "websocket control is refused only when the whole window is full");
  expect(molink::relay_write_fits(transport_channel::audio, 1024,
                                  639 * 1024, ws_window, ws_reserved,
                                  ws_file_share),
         "websocket audio may use the rest of the window");
}

void test_relay_scheduler_keeps_file_share_under_video_load() {
  const schedule_result without_share = simulate_relay_drain(0);
  const schedule_result with_share = simulate_relay_drain(
      molink::kRelayWebSocketFileShareBytes);
  const std::size_t without_total =
      without_share.file_bytes + without_share.video_bytes;
  const std::size_t with_total = with_share.file_bytes + with_share.video_bytes;
  std::printf("relay drain: no share file %.1f%% (%zu B), share file %.1f%% (%zu B)\n",
              without_total ? 100.0 * without_share.file_bytes / without_total : 0.0,
              without_share.file_bytes,
              with_total ? 100.0 * with_share.file_bytes / with_total : 0.0,
              with_share.file_bytes);
  expect(without_share.file_bytes * 100 <= without_total * 5,
         "without a file share video starves the file channel");
  expect(with_share.file_bytes * 100 >= with_total * 25,
         "a 256 KiB file share gives the file channel a real slice");
  expect(with_share.video_bytes > 0,
         "reserving the file share still lets video through");
  expect(with_share.file_bytes > without_share.file_bytes,
         "the file share increases delivered file bytes");
}

// A dead ICE pair has to reach the viewer as its own close code. The viewer
// reconnects through the relay only when it sees that number; the English
// reason text is a compatibility fallback, not the signal. This pins the code
// travelling unchanged from the ICE path through the switcher (which also has
// to close the relay behind it).
void test_ice_failure_close_code_reaches_viewer() {
  auto relay = std::make_shared<fake_transport>("relay");
  auto ice = std::make_shared<fake_transport>("ice");
  auto switcher = std::make_shared<switchable_transport>(relay);

  int close_code = 0;
  std::string close_reason;
  switcher->set_handlers(
      [](const std::string&) {}, [](const uint8_t*, std::size_t) {},
      [&close_code, &close_reason](int code, const std::string& reason) {
        close_code = code;
        close_reason = reason;
      });
  switcher->set_ice(ice);

  ice->receive_close(transport_close::ice_failed, "ICE path failed");
  expect(close_code == 4001, "ICE failure closes the viewer with code 4001");
  expect(close_code != transport_close::going_away,
         "ICE failure is no longer reported as a plain going-away");
  expect(close_reason == "ICE path failed",
         "the reason text survives for older viewers");
  expect(!relay->is_open(), "the relay is closed behind the dead ICE path");
  expect(switcher->is_open() == false, "the session is closed");
}

}  // namespace

int main() {
  test_relay_split();
  test_legacy_send_classifies_channel();
  test_file_channel_text_follows_file_carrier();
  test_switched_session_reports_relay_video_backlog();
  test_video_drops_follow_both_carriers();
  test_control_backlog_follows_the_active_carrier();
  test_ice_disconnect_grace_debounces_recovery();
  test_relay_loss_does_not_send_files_on_ice();
  test_asymmetric_peer_switch_preserves_control_once();
  test_relay_write_budget_reserves_control_space();
  test_relay_scheduler_keeps_file_share_under_video_load();
  test_ice_failure_close_code_reaches_viewer();
  std::printf("%d checks, %d failures\n", g_checks, g_failures);
  return g_failures == 0 ? 0 : 1;
}
