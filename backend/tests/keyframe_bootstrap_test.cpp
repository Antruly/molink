// Regression test for the field report
//
//   stream reject no-keyframe codec=16 key=0 seq=200 age=708
//
// A viewer with no picture can only drop a stateful-stream delta; the sender
// used to send it anyway (its key bit came from the capture's tile keyframe
// bookkeeping, which says "delta" for stream frames) and then wait for a
// keyframe nobody had asked for. plan_frame_send() is the sender-side
// decision: the key bit comes from the FRAME payload header the receiver
// decodes, and a delta for a session with no picture is not sent -- it is
// turned into exactly one keyframe request.

#include <cstdio>
#include <string>
#include <vector>

#include "protocol/frame_packet.h"
#include "transport/video_send.h"

namespace {

int g_failures = 0;
int g_checks = 0;

void expect(bool ok, const std::string& what) {
  ++g_checks;
  if (!ok) {
    ++g_failures;
    std::fprintf(stderr, "FAIL: %s\n", what.c_str());
  }
}

/// One low-delay stream picture (the field log's codec=16 is a stream codec);
/// `keyframe` sets the frame header bit exactly like the capture encoder does.
std::vector<std::uint8_t> stream_frame_payload(bool keyframe) {
  molink::protocol::frame_header header;
  header.frame_seq = 200;
  header.codec = static_cast<std::uint8_t>(molink::protocol::codec::vp9_stream);
  header.flags = keyframe ? molink::protocol::kFrameFlagKeyframe
                          : molink::protocol::kFrameFlagPartial;
  header.screen_w = 1920;
  header.screen_h = 1080;
  header.tile_w = 1920;
  header.tile_h = 1080;

  molink::protocol::tile_blob tile;
  tile.x = 0;
  tile.y = 0;
  tile.w = 1920;
  tile.h = 1080;
  tile.flags = molink::protocol::kTileFlagChanged;
  tile.data = {0x12, 0x34, 0x56, 0x78};

  std::vector<std::uint8_t> payload;
  std::string err;
  const bool built =
      molink::protocol::build_frame_payload(header, {tile}, payload, err);
  expect(built, "the test stream frame builds: " + err);
  return payload;
}

void test_first_stream_frame_without_keyframe_requests_one() {
  const std::vector<std::uint8_t> delta = stream_frame_payload(false);
  const std::vector<std::uint8_t> key = stream_frame_payload(true);

  // The reported input: the first video frame a fresh viewer sees is key=0.
  const molink::frame_send_plan first =
      molink::plan_frame_send(/*session_has_image=*/false, delta);
  expect(!first.send, "a first stream frame with key=0 is not sent");
  expect(first.request_keyframe,
         "the sender asks for a keyframe instead of dropping silently");
  const int keyframe_requests = first.request_keyframe ? 1 : 0;
  expect(keyframe_requests == 1,
         "the first key=0 frame produces exactly one keyframe request");
  expect((first.packet_flags & molink::protocol::kPacketFlagKeyframe) == 0,
         "the dropped delta is not mislabelled as a keyframe");

  // The keyframe that answers it bootstraps the viewer, and its packet flag is
  // copied from the frame header the receiver actually decodes.
  const molink::frame_send_plan bootstrap =
      molink::plan_frame_send(/*session_has_image=*/false, key);
  expect(bootstrap.send, "a keyframe is sent to a viewer with no picture");
  expect(!bootstrap.request_keyframe,
         "a keyframe does not ask for another keyframe");
  expect((bootstrap.packet_flags & molink::protocol::kPacketFlagKeyframe) != 0,
         "the packet key flag mirrors the payload frame header");

  // Once a picture is anchored, deltas flow normally.
  const molink::frame_send_plan after =
      molink::plan_frame_send(/*session_has_image=*/true, delta);
  expect(after.send, "an anchored viewer receives deltas");
  expect(!after.request_keyframe,
         "an anchored viewer needs no keyframe request");
}

}  // namespace

int main() {
  test_first_stream_frame_without_keyframe_requests_one();
  if (g_failures != 0) {
    std::fprintf(stderr, "%d/%d checks failed\n", g_failures, g_checks);
    return 1;
  }
  std::printf("keyframe_bootstrap: %d checks passed\n", g_checks);
  return 0;
}
