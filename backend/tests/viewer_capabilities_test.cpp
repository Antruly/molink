// Hello capability negotiation: the nested `capabilities` object, the flat
// booleans every client before 0.12.67 sends, and the precedence between them.

#include <cstdio>
#include <string>

#include <webapp/uvcpp_web_json.h>

#include "viewer_capabilities.h"

namespace {

using molink::read_viewer_capabilities;
using molink::viewer_capabilities;
using uvcpp::uvcpp_json;

int checks = 0;
int failures = 0;

void expect(bool value, const char* message) {
  ++checks;
  if (!value) {
    ++failures;
    std::printf("FAIL: %s\n", message);
  }
}

uvcpp_json parse(const char* text) {
  const uvcpp_json parsed = uvcpp_json::parse(text);
  if (parsed.is_null()) std::printf("FAIL: bad test JSON: %s\n", text);
  return parsed;
}

void test_legacy_flat_hello() {
  const viewer_capabilities caps = read_viewer_capabilities(parse(R"({
    "type":"hello","intent":"desktop",
    "h264_stream":true,"vp9_stream":true,"vp8_stream":false,
    "av1":true,"av1_native":true,"webrtc":true,"seq_clock":true,
    "tile_deflate":true,"video_push":true,
    "clipboard_stream":true,"clipboard_pull":true,"clipboard_ack":true
  })"));
  expect(!caps.nested_object, "flat hello has no object");
  expect(caps.h264, "flat h264_stream");
  expect(caps.vp9, "flat vp9_stream");
  expect(!caps.vp8, "flat vp8_stream false");
  expect(caps.av1, "flat av1");
  expect(caps.av1_stream, "flat av1_native maps to av1_stream");
  expect(caps.webrtc, "flat webrtc");
  expect(caps.seq_clock, "flat seq_clock");
  expect(caps.tile_deflate, "flat tile_deflate");
  expect(caps.video_push, "flat video_push");
  expect(caps.clipboard_stream, "flat clipboard_stream");
  expect(caps.clipboard_pull, "flat clipboard_pull");
  expect(caps.clipboard_ack, "flat clipboard_ack");
}

void test_object_hello() {
  const viewer_capabilities caps = read_viewer_capabilities(parse(R"({
    "type":"hello","intent":"desktop",
    "capabilities":{
      "video":{"h264":true,"vp9":false,"vp8":true,"av1":true,
               "av1_stream":true,"webrtc":false,"seq_clock":true,
               "tile_deflate":true,"video_push":true},
      "clipboard":{"stream":true,"pull":true}
    }
  })"));
  expect(caps.nested_object, "object hello is recognised");
  expect(caps.h264, "object h264");
  expect(!caps.vp9, "object vp9 false");
  expect(caps.vp8, "object vp8");
  expect(caps.av1, "object av1");
  expect(caps.av1_stream, "object av1_stream");
  expect(!caps.webrtc, "object webrtc false");
  expect(caps.seq_clock, "object seq_clock");
  expect(caps.tile_deflate, "object tile_deflate");
  expect(caps.video_push, "object video_push");
  expect(caps.clipboard_stream, "object clipboard.stream");
  expect(caps.clipboard_pull, "object clipboard.pull");
  expect(!caps.clipboard_ack, "object without ack leaves the receipt off");
}

void test_object_wins_over_flat() {
  // A client that sends both during the transition: the object is the newer
  // statement, so it decides. The flat value must not re-enable a codec the
  // viewer just turned off.
  const viewer_capabilities caps = read_viewer_capabilities(parse(R"({
    "h264_stream":true,"webrtc":true,"clipboard_stream":true,
    "capabilities":{"video":{"h264":false,"webrtc":false},
                    "clipboard":{"stream":false}}
  })"));
  expect(!caps.h264, "object false overrides flat true");
  expect(!caps.webrtc, "object false overrides flat webrtc true");
  expect(!caps.clipboard_stream, "object stream false overrides flat true");
}

void test_partial_object_falls_back_per_field() {
  // A field missing from the object keeps its flat value: older hosts only
  // understood the flat names, a client may still fill both.
  const viewer_capabilities caps = read_viewer_capabilities(parse(R"({
    "h264_stream":true,"tile_deflate":true,"clipboard_pull":true,
    "capabilities":{"video":{"vp9":true}}
  })"));
  expect(caps.vp9, "object vp9");
  expect(caps.h264, "missing object field falls back to flat h264_stream");
  expect(caps.tile_deflate, "missing object field falls back to flat");
  expect(caps.clipboard_pull, "missing clipboard group falls back to flat");
}

void test_unknown_and_wrong_types_are_ignored() {
  // A newer client may add groups and fields; a false-ish string is not a
  // capability claim. Neither may set a flag or break the read.
  const viewer_capabilities caps = read_viewer_capabilities(parse(R"({
    "h264_stream":"true",
    "capabilities":{
      "terminal":{"pty":true},
      "video":{"h264":"yes","vp9":true,"future_codec":true},
      "clipboard":{"stream":1,"future":true}
    }
  })"));
  expect(!caps.h264, "string is not a boolean claim");
  expect(caps.vp9, "known boolean beside unknown fields still reads");
  expect(!caps.clipboard_stream, "number is not a boolean claim");
  expect(!caps.clipboard_pull, "absent pull stays false");
}

void test_hyphenated_and_empty_hello() {
  const viewer_capabilities hyphenated =
      read_viewer_capabilities(parse(R"({"tile-deflate":true})"));
  expect(hyphenated.tile_deflate, "legacy hyphenated tile-deflate");
  const viewer_capabilities empty = read_viewer_capabilities(parse("{}"));
  expect(!empty.h264 && !empty.clipboard_pull && !empty.nested_object,
         "empty hello claims nothing");
  const viewer_capabilities array = read_viewer_capabilities(
      parse(R"({"capabilities":[]})"));
  expect(!array.nested_object, "non-object capabilities is ignored");
}

void test_clipboard_ack() {
  // The per-copy receipt is opt-in: `clipboard.ack` in the object, or the flat
  // `clipboard_ack` for hosts that only read the old shape. A viewer that says
  // nothing must never be sent an `applied` message, because an older client
  // reads every `clipboard` message as the remote value.
  const viewer_capabilities object = read_viewer_capabilities(parse(R"({
    "capabilities":{"clipboard":{"stream":true,"ack":true}}
  })"));
  expect(object.clipboard_ack, "object clipboard.ack");
  const viewer_capabilities flat =
      read_viewer_capabilities(parse(R"({"clipboard_ack":true})"));
  expect(flat.clipboard_ack, "flat clipboard_ack");
  // Both shapes at once: the object is the newer statement, so an explicit
  // false wins over the flat true the page still sends for older hosts.
  const viewer_capabilities off = read_viewer_capabilities(parse(R"({
    "clipboard_ack":true,"capabilities":{"clipboard":{"ack":false}}
  })"));
  expect(!off.clipboard_ack, "object ack false overrides flat true");
  const viewer_capabilities wrong = read_viewer_capabilities(
      parse(R"({"capabilities":{"clipboard":{"ack":"yes"}}})"));
  expect(!wrong.clipboard_ack, "string ack is not a boolean claim");
}

void test_json_shape() {
  viewer_capabilities caps;
  caps.h264 = true;
  caps.clipboard_pull = true;
  caps.clipboard_ack = true;
  const uvcpp_json out = molink::viewer_capabilities_json(caps);
  expect(out["h264"].get<bool>(), "json carries h264");
  expect(out["clipboard_pull"].get<bool>(), "json carries clipboard_pull");
  expect(out["clipboard_ack"].get<bool>(), "json carries clipboard_ack");
  expect(!out["vp9"].get<bool>(), "json carries the falses too");
  expect(out.contains("video_push"), "json names every field");
}

}  // namespace

int main() {
  test_legacy_flat_hello();
  test_object_hello();
  test_object_wins_over_flat();
  test_partial_object_falls_back_per_field();
  test_unknown_and_wrong_types_are_ignored();
  test_hyphenated_and_empty_hello();
  test_clipboard_ack();
  test_json_shape();
  std::printf("%d checks, %d failures\n", checks, failures);
  return failures == 0 ? 0 : 1;
}
